// StockingBake - offline BaseColor/Normal baker for Community Shaders Stocking Material bake jobs.
//
// Reads Data\StockingMaterials\BakeJobs\bake_*.json and writes preserved-format DDS
// plus PNG previews per BaseColor and Normal texture. BaseColor math mirrors the Stocking
// shader's color/AO path; Normal math mirrors its normalStrength + custom weave path.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <windows.h>

#include <bcrypt.h>
#include <d3d11.h>
#include <objbase.h>
#include <wincodec.h>

#include <DirectXTex.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
	constexpr wchar_t kToolName[] = L"StockingBake";
	constexpr wchar_t kToolVersion[] = L"1.8.1";

	std::string HexHr(HRESULT a_hr);

	// ---------------------------------------------------------------------------------------------------------
	// Text / path helpers
	// ---------------------------------------------------------------------------------------------------------

	std::wstring Utf8ToWide(std::string_view a_text)
	{
		if (a_text.empty()) {
			return {};
		}
		int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0);
		UINT codePage = CP_UTF8;
		DWORD flags = MB_ERR_INVALID_CHARS;
		if (length <= 0) {
			length = MultiByteToWideChar(CP_ACP, 0, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0);
			codePage = CP_ACP;
			flags = 0;
		}
		if (length <= 0) {
			return {};
		}
		std::wstring result(static_cast<size_t>(length), L'\0');
		MultiByteToWideChar(codePage, flags, a_text.data(), static_cast<int>(a_text.size()), result.data(), length);
		return result;
	}

	std::string WideToUtf8(std::wstring_view a_text)
	{
		if (a_text.empty()) {
			return {};
		}
		int length = WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0, nullptr, nullptr);
		if (length <= 0) {
			return {};
		}
		std::string result(static_cast<size_t>(length), '\0');
		WideCharToMultiByte(CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), result.data(), length, nullptr, nullptr);
		return result;
	}

	std::string PathToUtf8(const fs::path& a_path)
	{
		return WideToUtf8(a_path.wstring());
	}

	std::wstring ToLower(std::wstring a_text)
	{
		for (auto& ch : a_text) {
			ch = static_cast<wchar_t>(std::towlower(ch));
		}
		return a_text;
	}

	bool ContainsNoCase(std::wstring_view a_haystack, std::wstring_view a_needle)
	{
		if (a_needle.empty()) {
			return true;
		}
		std::wstring haystack = ToLower(std::wstring(a_haystack));
		const std::wstring needle = ToLower(std::wstring(a_needle));
		return haystack.find(needle) != std::wstring::npos;
	}

	std::string TrimAsciiNarrow(std::string_view a_text)
	{
		size_t begin = 0;
		size_t end = a_text.size();
		while (begin < end && (a_text[begin] == ' ' || a_text[begin] == '\t' || a_text[begin] == '\r' || a_text[begin] == '\n')) {
			++begin;
		}
		while (end > begin && (a_text[end - 1] == ' ' || a_text[end - 1] == '\t' || a_text[end - 1] == '\r' || a_text[end - 1] == '\n')) {
			--end;
		}
		return std::string(a_text.substr(begin, end - begin));
	}

	std::wstring NormalizeVirtualPath(std::wstring_view a_raw)
	{
		std::wstring text(a_raw);
		std::replace(text.begin(), text.end(), L'/', L'\\');

		std::vector<std::wstring> parts;
		size_t start = 0;
		while (start <= text.size()) {
			const size_t pos = text.find(L'\\', start);
			std::wstring part = pos == std::wstring::npos ? text.substr(start) : text.substr(start, pos - start);
			start = pos == std::wstring::npos ? text.size() + 1 : pos + 1;
			if (part.empty() || part == L".") {
				continue;
			}
			if (part == L"..") {
				throw std::runtime_error("virtual texture path contains '..': " + WideToUtf8(a_raw));
			}
			if (part.find(L':') != std::wstring::npos) {
				throw std::runtime_error("virtual texture path is absolute: " + WideToUtf8(a_raw));
			}
			if (parts.empty() && _wcsicmp(part.c_str(), L"data") == 0) {
				continue;
			}
			parts.push_back(std::move(part));
		}
		if (parts.empty()) {
			throw std::runtime_error("empty virtual texture path");
		}
		std::wstring result;
		for (size_t i = 0; i < parts.size(); ++i) {
			if (i != 0) {
				result += L'\\';
			}
			result += parts[i];
		}
		return result;
	}

	// Body and hand skin maps are shared actor assets and must never be written
	// by the stocking bake tool.
	bool IsExcludedSkinTexture(std::wstring_view a_path)
	{
		const std::wstring path = ToLower(std::wstring(a_path));
		static constexpr const wchar_t* kExcludedTokens[] = {
			L"\\bodychange\\",
			L"\\femalebody",
			L"\\femalehands",
			L"\\femalehead",
			L"\\malebody",
			L"\\malehands",
			L"\\malehead",
		};
		for (const wchar_t* token : kExcludedTokens) {
			if (path.find(token) != std::wstring::npos) {
				return true;
			}
		}
		return false;
	}

	void RemoveExcludedSkinTextures(std::vector<std::wstring>& a_textures)
	{
		a_textures.erase(
			std::remove_if(a_textures.begin(), a_textures.end(), [](const std::wstring& a_texture) {
				return IsExcludedSkinTexture(a_texture);
			}),
			a_textures.end());
	}

	std::string GenericPathUtf8(const fs::path& a_path)
	{
		return WideToUtf8(a_path.generic_wstring());
	}

	void EnsureParentDirectory(const fs::path& a_file)
	{
		const fs::path parent = a_file.parent_path();
		if (!parent.empty()) {
			std::error_code ec;
			fs::create_directories(parent, ec);
			if (ec) {
				throw std::runtime_error("cannot create output directory '" + PathToUtf8(parent) + "': " + ec.message());
			}
		}
	}

	std::string ReadTextFile(const fs::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		if (!in) {
			throw std::runtime_error("cannot open file '" + PathToUtf8(a_path) + "'");
		}
		in.seekg(0, std::ios::end);
		const std::streamoff size = in.tellg();
		in.seekg(0, std::ios::beg);
		std::string data(static_cast<size_t>(std::max<std::streamoff>(size, 0)), '\0');
		if (!data.empty()) {
			in.read(data.data(), static_cast<std::streamsize>(data.size()));
		}
		if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF && static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF) {
			data.erase(0, 3);
		}
		return data;
	}

	bool Sha256File(const fs::path& a_path, std::string& a_hex, std::wstring& a_error)
	{
		a_hex.clear();
		a_error.clear();
		BCRYPT_ALG_HANDLE algorithm = nullptr;
		BCRYPT_HASH_HANDLE hash = nullptr;
		bool success = false;
		try {
			NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
			if (status < 0) {
				throw std::runtime_error("BCryptOpenAlgorithmProvider failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
			if (status < 0) {
				throw std::runtime_error("BCryptCreateHash failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			std::ifstream in(a_path, std::ios::binary);
			if (!in) {
				throw std::runtime_error("cannot open file for hashing: " + PathToUtf8(a_path));
			}
			std::vector<char> buffer(1024 * 1024);
			while (in) {
				in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
				const std::streamsize got = in.gcount();
				if (got > 0) {
					status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(got), 0);
					if (status < 0) {
						throw std::runtime_error("BCryptHashData failed: " + HexHr(static_cast<HRESULT>(status)));
					}
				}
			}
			if (in.bad()) {
				throw std::runtime_error("read error while hashing: " + PathToUtf8(a_path));
			}
			std::array<unsigned char, 32> digest{};
			status = BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
			if (status < 0) {
				throw std::runtime_error("BCryptFinishHash failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			static constexpr char kHex[] = "0123456789abcdef";
			a_hex.resize(digest.size() * 2);
			for (size_t i = 0; i < digest.size(); ++i) {
				a_hex[i * 2] = kHex[digest[i] >> 4];
				a_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
			}
			success = true;
		} catch (const std::exception& e) {
			a_error = Utf8ToWide(e.what());
		}
		if (hash) {
			BCryptDestroyHash(hash);
		}
		if (algorithm) {
			BCryptCloseAlgorithmProvider(algorithm, 0);
		}
		return success;
	}

	bool Sha256String(const std::string& a_text, std::string& a_hex, std::wstring& a_error)
	{
		a_hex.clear();
		a_error.clear();
		BCRYPT_ALG_HANDLE algorithm = nullptr;
		BCRYPT_HASH_HANDLE hash = nullptr;
		bool success = false;
		try {
			NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
			if (status < 0) {
				throw std::runtime_error("BCryptOpenAlgorithmProvider failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
			if (status < 0) {
				throw std::runtime_error("BCryptCreateHash failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(a_text.data())), static_cast<ULONG>(a_text.size()), 0);
			if (status < 0) {
				throw std::runtime_error("BCryptHashData failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			std::array<unsigned char, 32> digest{};
			status = BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
			if (status < 0) {
				throw std::runtime_error("BCryptFinishHash failed: " + HexHr(static_cast<HRESULT>(status)));
			}
			static constexpr char kHex[] = "0123456789abcdef";
			a_hex.resize(digest.size() * 2);
			for (size_t i = 0; i < digest.size(); ++i) {
				a_hex[i * 2] = kHex[digest[i] >> 4];
				a_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
			}
			success = true;
		} catch (const std::exception& e) {
			a_error = Utf8ToWide(e.what());
		}
		if (hash) {
			BCryptDestroyHash(hash);
		}
		if (algorithm) {
			BCryptCloseAlgorithmProvider(algorithm, 0);
		}
		return success;
	}

	// ---------------------------------------------------------------------------------------------------------
	// Options
	// ---------------------------------------------------------------------------------------------------------

	struct Options
	{
		std::vector<fs::path> jobs;
		fs::path jobsDir;
		fs::path outDir;
		fs::path dataRoot;
		fs::path mo2Root;
		fs::path gameData;
		std::wstring profile;
		fs::path describePath;
		fs::path cleanupOrphansReport;
		bool swap = false;
		bool restore = false;
		bool restoreAll = false;
		std::vector<std::wstring> only;
		std::vector<std::wstring> exclude;
		int previewSize = 2048;
		bool useGpu = true;
	};

	void PrintUsage()
	{
		std::wcout << L"StockingBake " << kToolVersion << L"\n\n";
		std::wcout << L"Usage:\n";
		std::wcout << L"  StockingBake --jobs <BakeJobs dir> --out <BakeOut dir> --mo2-root <MO2 root>\n";
		std::wcout << L"  StockingBake --job <bake_x.json> --out <BakeOut dir> --data-root <Data dir>\n\n";
		std::wcout << L"Source selection (pick one mode):\n";
		std::wcout << L"  --mo2-root <dir>       Use MO2 overwrite + enabled mods + game Data as the file resolution order.\n";
		std::wcout << L"  --profile <name>       Optional with --mo2-root. Defaults to the active MO2 profile.\n";
		std::wcout << L"  --game-data <dir>      Optional with --mo2-root. Defaults to gamePath/Data from ModOrganizer.ini.\n";
		std::wcout << L"  --data-root <dir>      Directly use one Data directory (or a VFS view).\n\n";
		std::wcout << L"  --describe <file>      Write a JSON path report and exit without baking.\n";
		std::wcout << L"  --swap                 Replace the current winning source texture in place (live mode).\n";
		std::wcout << L"  --restore              Restore source textures from reference backups for the selected jobs.\n";
		std::wcout << L"  --restore-all          Restore every swap marker found under the output directory.\n";
		std::wcout << L"  --cleanup-orphans <file>  Remove jobs/BakeOut for deleted equipment and write a JSON report.\n";
		std::wcout << L"Other options:\n";
		std::wcout << L"  --only <substring>     Bake only textures whose virtual path contains the substring (repeatable).\n";
		std::wcout << L"  --exclude <substring>  Skip textures whose virtual path contains the substring (repeatable).\n";
		std::wcout << L"  --preview-size <n>     Max PNG preview dimension (default 2048).\n";
		std::wcout << L"  --cpu                  Disable DirectCompute compression.\n";
		std::wcout << L"  --help                 Show this help.\n";
	}

	std::vector<fs::path> CollectJobs(const Options& a_options)
	{
		std::vector<fs::path> jobs = a_options.jobs;
		if (!a_options.jobsDir.empty()) {
			std::error_code ec;
			if (!fs::is_directory(a_options.jobsDir, ec)) {
				throw std::runtime_error("jobs directory does not exist: " + PathToUtf8(a_options.jobsDir));
			}
			for (const auto& entry : fs::directory_iterator(a_options.jobsDir, ec)) {
				if (ec) {
					break;
				}
				std::error_code fileEc;
				if (!entry.is_regular_file(fileEc)) {
					continue;
				}
				const std::wstring name = ToLower(entry.path().filename().wstring());
				if (name.rfind(L"bake_", 0) == 0 && name.size() > 5 && name.substr(name.size() - 5) == L".json") {
					jobs.push_back(entry.path());
				}
			}
			if (ec) {
				throw std::runtime_error("cannot enumerate jobs directory: " + PathToUtf8(a_options.jobsDir));
			}
		}

		std::sort(jobs.begin(), jobs.end(), [](const fs::path& a_left, const fs::path& a_right) {
			return ToLower(a_left.filename().wstring()) < ToLower(a_right.filename().wstring());
		});
		std::vector<fs::path> unique;
		std::set<std::wstring> seen;
		for (const auto& job : jobs) {
			std::error_code ec;
			const fs::path canonical = fs::weakly_canonical(job, ec);
			const std::wstring key = ToLower((ec ? job : canonical).wstring());
			if (seen.insert(key).second) {
				unique.push_back(job);
			}
		}
		return unique;
	}

	fs::path InferOutputDirectory(const Options& a_options, const std::vector<fs::path>& a_jobs)
	{
		if (!a_options.outDir.empty()) {
			return a_options.outDir;
		}
		if (!a_options.jobsDir.empty()) {
			const fs::path parent = a_options.jobsDir.parent_path();
			if (_wcsicmp(parent.filename().c_str(), L"BakeJobs") == 0) {
				return parent.parent_path() / L"BakeOut";
			}
			return parent / L"BakeOut";
		}
		if (!a_jobs.empty()) {
			const fs::path parent = a_jobs.front().parent_path();
			if (_wcsicmp(parent.filename().c_str(), L"BakeJobs") == 0) {
				return parent.parent_path() / L"BakeOut";
			}
			return parent / L"BakeOut";
		}
		return fs::current_path() / L"BakeOut";
	}

	// ---------------------------------------------------------------------------------------------------------
	// MO2 environment detection + virtual file resolution
	// ---------------------------------------------------------------------------------------------------------

	struct Mo2Ini
	{
		std::map<std::string, std::wstring> values;
	};

	std::wstring DecodeMo2Value(const std::string& a_value)
	{
		std::string value = a_value;
		if (const std::string prefix = "@ByteArray("; value.rfind(prefix, 0) == 0 && !value.empty() && value.back() == ')') {
			std::string bytes;
			for (size_t i = prefix.size(); i + 1 < value.size(); ++i) {
				const char ch = value[i];
				if (ch == '\\' && i + 1 < value.size()) {
					const char next = value[i + 1];
					if (next == 'x' || next == 'X') {
						if (i + 3 < value.size() - 1) {
							auto hex = [](char c) -> int {
								if (c >= '0' && c <= '9')
									return c - '0';
								if (c >= 'a' && c <= 'f')
									return c - 'a' + 10;
								if (c >= 'A' && c <= 'F')
									return c - 'A' + 10;
								return -1;
							};
							const int hi = hex(value[i + 2]);
							const int lo = hex(value[i + 3]);
							if (hi >= 0 && lo >= 0) {
								bytes.push_back(static_cast<char>((hi << 4) | lo));
								i += 3;
								continue;
							}
						}
						bytes.push_back('\\');
					} else {
						bytes.push_back(next);
						++i;
					}
				} else {
					bytes.push_back(ch);
				}
			}
			return Utf8ToWide(bytes);
		}
		if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
			value = value.substr(1, value.size() - 2);
		}
		return Utf8ToWide(value);
	}

	Mo2Ini ParseMo2Ini(const fs::path& a_path)
	{
		Mo2Ini ini;
		const std::string text = ReadTextFile(a_path);
		size_t lineStart = 0;
		while (lineStart <= text.size()) {
			const size_t lineEnd = text.find('\n', lineStart);
			std::string line = lineEnd == std::string::npos ? text.substr(lineStart) : text.substr(lineStart, lineEnd - lineStart);
			lineStart = lineEnd == std::string::npos ? text.size() + 1 : lineEnd + 1;
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			const std::string trimmed = TrimAsciiNarrow(line);
			if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
				continue;
			}
			const size_t equals = trimmed.find('=');
			if (equals == std::string::npos) {
				continue;
			}
			const std::string key = TrimAsciiNarrow(trimmed.substr(0, equals));
			const std::string rawValue = TrimAsciiNarrow(trimmed.substr(equals + 1));
			if (!key.empty()) {
				ini.values[key] = DecodeMo2Value(rawValue);
			}
		}
		return ini;
	}

	bool PathsEquivalent(const fs::path& a_left, const fs::path& a_right)
	{
		std::error_code ec;
		const fs::path left = fs::weakly_canonical(a_left, ec);
		if (ec) {
			return false;
		}
		const fs::path right = fs::weakly_canonical(a_right, ec);
		if (ec) {
			return false;
		}
		return _wcsicmp(left.c_str(), right.c_str()) == 0;
	}

	std::optional<Mo2Ini> FindMo2Config(const fs::path& a_roots, fs::path* a_configPath, std::wstring* a_activeProfile)
	{
		std::vector<fs::path> candidates;
		if (fs::exists(a_roots / L"ModOrganizer.ini")) {
			candidates.push_back(a_roots / L"ModOrganizer.ini");
		}
		const wchar_t* localAppData = _wgetenv(L"LOCALAPPDATA");
		if (localAppData && *localAppData) {
			for (const wchar_t* app : { L"ModOrganizer", L"ModOrganizer2" }) {
				const fs::path local(localAppData ? localAppData : L"");
				const fs::path base = local / app;
				std::error_code ec;
				if (!fs::is_directory(base, ec)) {
					continue;
				}
				for (fs::directory_iterator it(base, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
					const fs::path ini = it->path() / L"ModOrganizer.ini";
					if (fs::is_regular_file(ini, ec)) {
						candidates.push_back(ini);
					}
				}
			}
		}

		for (const auto& candidate : candidates) {
			std::error_code ec;
			if (!fs::is_regular_file(candidate, ec)) {
				continue;
			}
			const Mo2Ini ini = ParseMo2Ini(candidate);
			const auto baseIt = ini.values.find("base_directory");
			if (baseIt == ini.values.end() || baseIt->second.empty()) {
				continue;
			}
			if (!PathsEquivalent(baseIt->second, a_roots)) {
				continue;
			}
			if (a_configPath) {
				*a_configPath = candidate;
			}
			if (a_activeProfile) {
				const auto profileIt = ini.values.find("selected_profile");
				if (profileIt != ini.values.end()) {
					*a_activeProfile = profileIt->second;
				}
			}
			return ini;
		}
		return std::nullopt;
	}

	std::wstring ReplaceAllNoCase(std::wstring a_text, std::wstring_view a_from, std::wstring_view a_to)
	{
		std::wstring result;
		result.reserve(a_text.size());
		const std::wstring lowerText = ToLower(a_text);
		const std::wstring lowerFrom = ToLower(std::wstring(a_from));
		size_t pos = 0;
		while (pos < a_text.size()) {
			const size_t found = lowerFrom.empty() ? std::wstring::npos : lowerText.find(lowerFrom, pos);
			if (found == std::wstring::npos) {
				result += a_text.substr(pos);
				break;
			}
			result += a_text.substr(pos, found - pos);
			result += a_to;
			pos = found + lowerFrom.size();
		}
		return result;
	}

	fs::path ExpandMo2Directory(const std::wstring& a_value, const fs::path& a_base)
	{
		std::wstring value = ReplaceAllNoCase(a_value, L"%BASE_DIR%", a_base.wstring());
		std::replace(value.begin(), value.end(), L'/', L'\\');
		fs::path path(value);
		if (path.is_relative()) {
			path = a_base / path;
		}
		return path;
	}

	fs::path LeadingDataDir(const fs::path& a_path)
	{
		std::error_code ec;
		if (fs::is_directory(a_path, ec) && fs::is_directory(a_path / L"Data", ec)) {
			return a_path / L"Data";
		}
		return a_path;
	}

	std::vector<fs::path> LoadEnabledMods(const fs::path& a_profileDir, const fs::path& a_modsDir)
	{
		std::vector<fs::path> result;
		const fs::path modlist = a_profileDir / L"modlist.txt";
		std::string text;
		try {
			text = ReadTextFile(modlist);
		} catch (const std::exception&) {
			throw std::runtime_error("cannot read MO2 modlist: " + PathToUtf8(modlist));
		}
		// MO2 stores modlist.txt top-to-bottom as highest-priority-first, i.e. the first
		// enabled mod that provides a file wins (same effective winner as the MO2 left pane).
		size_t start = 0;
		while (start <= text.size()) {
			const size_t end = text.find('\n', start);
			std::string line = end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
			start = end == std::string::npos ? text.size() + 1 : end + 1;
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			if (line.size() < 2 || line[0] != '+') {
				continue;
			}
			const std::wstring name = Utf8ToWide(std::string_view(line).substr(1));
			if (name.empty()) {
				continue;
			}
			const fs::path modDir = a_modsDir / name;
			std::error_code ec;
			if (fs::is_directory(modDir, ec)) {
				result.push_back(modDir);
			}
		}
		return result;
	}

	struct Mo2Environment
	{
		fs::path mo2Root;
		fs::path modsDir;
		fs::path overwriteDir;
		fs::path profilesDir;
		fs::path profileDir;
		fs::path baseDataDir;
		std::wstring profileName;
		std::vector<fs::path> modDirs;
		fs::path configPath;
	};

	Mo2Environment DetectMo2Environment(const fs::path& a_root, const std::wstring& a_explicitProfile, const fs::path& a_explicitGameData)
	{
		Mo2Environment env;
		env.mo2Root = a_root;
		fs::path configPath;
		std::wstring activeProfile;
		const std::optional<Mo2Ini> ini = FindMo2Config(a_root, &configPath, &activeProfile);
		env.configPath = configPath;

		fs::path baseDir = a_root;
		fs::path gamePath;
		if (ini) {
			if (const auto it = ini->values.find("base_directory"); it != ini->values.end() && !it->second.empty()) {
				baseDir = ExpandMo2Directory(it->second, a_root);
			}
			if (const auto it = ini->values.find("mod_directory"); it != ini->values.end() && !it->second.empty()) {
				env.modsDir = ExpandMo2Directory(it->second, baseDir);
			}
			if (const auto it = ini->values.find("overwrite_directory"); it != ini->values.end() && !it->second.empty()) {
				env.overwriteDir = ExpandMo2Directory(it->second, baseDir);
			}
			if (const auto it = ini->values.find("profiles_directory"); it != ini->values.end() && !it->second.empty()) {
				env.profilesDir = ExpandMo2Directory(it->second, baseDir);
			}
			if (const auto it = ini->values.find("gamePath"); it != ini->values.end() && !it->second.empty()) {
				gamePath = fs::path(it->second);
			}
		}
		if (env.modsDir.empty()) {
			env.modsDir = baseDir / L"mods";
		}
		if (env.overwriteDir.empty()) {
			env.overwriteDir = baseDir / L"overwrite";
		}
		if (env.profilesDir.empty()) {
			env.profilesDir = baseDir / L"profiles";
		}

		env.profileName = !a_explicitProfile.empty() ? a_explicitProfile : activeProfile;
		if (env.profileName.empty()) {
			throw std::runtime_error("could not determine the active MO2 profile; pass --profile");
		}
		env.profileDir = env.profilesDir / env.profileName;

		std::error_code ec;
		if (!fs::is_directory(env.profileDir, ec)) {
			throw std::runtime_error("MO2 profile directory does not exist: " + PathToUtf8(env.profileDir));
		}
		if (!fs::is_directory(env.modsDir, ec)) {
			throw std::runtime_error("MO2 mods directory does not exist: " + PathToUtf8(env.modsDir));
		}
		env.modDirs = LoadEnabledMods(env.profileDir, env.modsDir);

		if (!a_explicitGameData.empty()) {
			env.baseDataDir = LeadingDataDir(a_explicitGameData);
		} else if (!gamePath.empty()) {
			env.baseDataDir = LeadingDataDir(gamePath);
		}
		return env;
	}

	class TextureResolver
	{
	public:
		static TextureResolver Direct(fs::path a_dataRoot)
		{
			TextureResolver resolver;
			resolver.direct_ = true;
			resolver.dataRoot_ = LeadingDataDir(a_dataRoot);
			return resolver;
		}

		static TextureResolver Mo2(Mo2Environment a_env)
		{
			TextureResolver resolver;
			resolver.direct_ = false;
			resolver.overwriteDir_ = std::move(a_env.overwriteDir);
			resolver.modDirs_ = std::move(a_env.modDirs);
			resolver.baseDataDir_ = std::move(a_env.baseDataDir);
			return resolver;
		}

		struct ResolvedFile
		{
			fs::path path;
			std::wstring provider;
		};

		std::optional<ResolvedFile> ResolveDetailed(const std::wstring& a_virtualPath) const
		{
			std::wstring normalized;
			try {
				normalized = NormalizeVirtualPath(a_virtualPath);
			} catch (const std::exception&) {
				return std::nullopt;
			}
			const fs::path relative(normalized);
			if (direct_) {
				const fs::path candidate = dataRoot_ / relative;
				std::error_code ec;
				if (fs::is_regular_file(candidate, ec)) {
					return ResolvedFile{ candidate, L"direct data root" };
				}
				return std::nullopt;
			}
			std::error_code ec;
			if (!overwriteDir_.empty()) {
				const fs::path candidate = overwriteDir_ / relative;
				if (fs::is_regular_file(candidate, ec)) {
					return ResolvedFile{ candidate, L"overwrite" };
				}
			}
			for (const auto& mod : modDirs_) {
				const fs::path candidate = mod / relative;
				if (fs::is_regular_file(candidate, ec)) {
					return ResolvedFile{ candidate, L"mod: " + mod.filename().wstring() };
				}
			}
			if (!baseDataDir_.empty()) {
				const fs::path candidate = baseDataDir_ / relative;
				if (fs::is_regular_file(candidate, ec)) {
					return ResolvedFile{ candidate, L"game Data" };
				}
			}
			return std::nullopt;
		}

		std::optional<fs::path> Resolve(const std::wstring& a_virtualPath) const
		{
			const std::optional<ResolvedFile> resolved = ResolveDetailed(a_virtualPath);
			return resolved ? std::optional<fs::path>(resolved->path) : std::nullopt;
		}

		bool IsDirect() const { return direct_; }
		std::optional<fs::path> OverwriteDirectory() const
		{
			if (direct_ || overwriteDir_.empty()) {
				return std::nullopt;
			}
			return overwriteDir_;
		}

	private:
		bool direct_ = false;
		fs::path dataRoot_;
		fs::path overwriteDir_;
		std::vector<fs::path> modDirs_;
		fs::path baseDataDir_;
	};

	// ---------------------------------------------------------------------------------------------------------
	// Bake parameters + color math (mirrors ApplyBaseColor / SampleWeaveAo / ApplyOpacity)
	// ---------------------------------------------------------------------------------------------------------

	struct BakeParams
	{
		float tintHue = 0.0f;
		float tintSaturation = 0.0f;
		float tintOverride = 0.0f;  // "Coverage" in the shader's ApplyBaseColor
		float alphaDrivenTint = 0.0f;
		float tintColorValue = 1.0f;
		float transparency = 0.0f;
		float overallOpacity = 1.0f;
		float aoStrength = 0.0f;
		float normalStrength = 1.0f;
		float knitStrength = 0.0f;
		float knitScale = 1.0f;
		float knitRotation = 0.0f;
		float knitTargetStd = 0.34f;
		bool knitFlipY = false;
		std::wstring knitCustomPath;
	};

	BakeParams ParseBakeParams(const json& a_job)
	{
		const json& params = a_job.at("parameters");
		BakeParams out;
		out.tintHue = params.value("tintHue", 0.0f);
		out.tintSaturation = params.value("tintSaturation", 0.0f);
		out.tintOverride = params.value("tintOverride", 0.0f);
		out.alphaDrivenTint = params.value("alphaDrivenTint", 0.0f);
		out.tintColorValue = params.value("tintColorValue", 1.0f);
		out.transparency = params.value("transparency", 0.0f);
		out.overallOpacity = params.value("overallOpacity", 1.0f);
		out.aoStrength = params.value("aoStrength", 0.0f);
		out.normalStrength = params.value("normalStrength", 1.0f);
		out.knitStrength = params.value("knitStrength", 0.0f);
		out.knitScale = params.value("knitScale", 1.0f);
		out.knitRotation = params.value("knitRotation", 0.0f);
		out.knitTargetStd = params.value("knitTargetStd", 0.34f);
		out.knitFlipY = params.value("knitFlipY", false);
		out.knitCustomPath = Utf8ToWide(params.value("knitCustomPath", std::string()));
		return out;
	}

	std::string NormalizeSignaturePath(std::string a_path)
	{
		std::replace(a_path.begin(), a_path.end(), '/', '\\');
		std::transform(a_path.begin(), a_path.end(), a_path.begin(), [](unsigned char a_char) {
			return static_cast<char>(std::tolower(a_char));
		});
		return a_path;
	}

	std::vector<std::string> SignatureTextureList(const json& a_job, const char* a_key)
	{
		std::vector<std::string> result;
		const auto equipment = a_job.find("equipment");
		if (equipment == a_job.end() || !equipment->is_object()) {
			return result;
		}
		const auto values = equipment->find(a_key);
		if (values == equipment->end() || !values->is_array()) {
			return result;
		}
		for (const auto& value : *values) {
			if (value.is_string()) {
				result.push_back(NormalizeSignaturePath(value.get<std::string>()));
			}
		}
		std::sort(result.begin(), result.end());
		result.erase(std::unique(result.begin(), result.end()), result.end());
		return result;
	}

	/**
	 * @brief Canonical hash of the inputs that affect the baked DDS files.
	 *
	 * Runtime-only sliders (gloss, specular, anisotropy, highlight, thickness, ...),
	 * preset identity and equipment identity are intentionally excluded.
	 */
	std::string BuildBakeSignature(const json& a_job)
	{
		const BakeParams params = ParseBakeParams(a_job);
		json signature;
		signature["format"] = "StockingMaterialBakeSignature";
		signature["version"] = 1;
		signature["textures"] = SignatureTextureList(a_job, "textures");
		signature["normalTextures"] = SignatureTextureList(a_job, "normalTextures");

		json bake;
		bake["tintHue"] = params.tintHue;
		bake["tintSaturation"] = params.tintSaturation;
		bake["tintColorValue"] = params.tintColorValue;
		bake["tintOverride"] = params.tintOverride;
		bake["alphaDrivenTint"] = params.alphaDrivenTint;
		bake["transparency"] = params.transparency;
		bake["overallOpacity"] = params.overallOpacity;
		bake["aoStrength"] = params.aoStrength;
		bake["normalStrength"] = params.normalStrength;
		bake["knitStrength"] = params.knitStrength;
		bake["knitScale"] = params.knitScale;
		bake["knitRotation"] = params.knitRotation;
		bake["knitTargetStd"] = params.knitTargetStd;
		bake["knitFlipY"] = params.knitFlipY;
		bake["knitCustomPath"] = NormalizeSignaturePath(WideToUtf8(params.knitCustomPath));
		signature["bake"] = bake;

		std::string hash;
		std::wstring error;
		if (!Sha256String(signature.dump(), hash, error)) {
			throw std::runtime_error("cannot hash bake signature: " + WideToUtf8(error));
		}
		return hash;
	}

	struct Float3
	{
		float x = 0.0f;
		float y = 0.0f;
		float z = 0.0f;
	};

	float Saturate(float a_value)
	{
		return std::clamp(a_value, 0.0f, 1.0f);
	}

	Float3 Add(Float3 a_left, Float3 a_right)
	{
		return { a_left.x + a_right.x, a_left.y + a_right.y, a_left.z + a_right.z };
	}

	Float3 Sub(Float3 a_left, Float3 a_right)
	{
		return { a_left.x - a_right.x, a_left.y - a_right.y, a_left.z - a_right.z };
	}

	Float3 Mul(Float3 a_value, float a_scale)
	{
		return { a_value.x * a_scale, a_value.y * a_scale, a_value.z * a_scale };
	}

	Float3 Lerp(Float3 a_left, Float3 a_right, float a_t)
	{
		return {
			a_left.x + (a_right.x - a_left.x) * a_t,
			a_left.y + (a_right.y - a_left.y) * a_t,
			a_left.z + (a_right.z - a_left.z) * a_t
		};
	}

	float Dot(Float3 a_left, Float3 a_right)
	{
		return a_left.x * a_right.x + a_left.y * a_right.y + a_left.z * a_right.z;
	}

	Float3 Cross(Float3 a_left, Float3 a_right)
	{
		return {
			a_left.y * a_right.z - a_left.z * a_right.y,
			a_left.z * a_right.x - a_left.x * a_right.z,
			a_left.x * a_right.y - a_left.y * a_right.x
		};
	}

	float Frac(float a_value)
	{
		return a_value - std::floor(a_value);
	}

	Float3 HueUnit(float a_hue)
	{
		Float3 result;
		const float offsets[3] = { 1.0f, 2.0f / 3.0f, 1.0f / 3.0f };
		float out[3] = { 0.0f, 0.0f, 0.0f };
		for (int i = 0; i < 3; ++i) {
			const float t = Frac(a_hue + offsets[i]) * 6.0f - 3.0f;
			out[i] = Saturate(std::fabs(t) - 1.0f);
		}
		result = { out[0], out[1], out[2] };
		return result;
	}

	float ApplyOpacity(float a_alpha, const BakeParams& a_params)
	{
		const float transparency = Saturate(a_params.transparency);
		const float overall = Saturate(a_params.overallOpacity);
		const float alphaBeforeOverall = Saturate(a_alpha * (1.0f - transparency));
		const float transparencyScale = 1.0f + 2.0f * (1.0f - overall);
		return Saturate(1.0f - (1.0f - alphaBeforeOverall) * transparencyScale);
	}

	// ---------------------------------------------------------------------------------------------------------
	// Custom weave AO mask: same normal normalization + curvature AO as StockingMaterial::LoadCustomKnit
	// ---------------------------------------------------------------------------------------------------------

	struct KnitData
	{
		size_t width = 0;
		size_t height = 0;
		std::vector<float> alpha;
		std::vector<float> nx;
		std::vector<float> ny;

		bool Valid() const { return width > 0 && height > 0 && alpha.size() == width * height; }
		bool NormalValid() const { return Valid() && nx.size() == width * height && ny.size() == width * height; }

		float Sample(float a_u, float a_v) const
		{
			if (!Valid()) {
				return 0.0f;
			}
			const float u = Frac(a_u);
			const float v = Frac(a_v);
			const float fx = u * static_cast<float>(width) - 0.5f;
			const float fy = v * static_cast<float>(height) - 0.5f;
			const int x0 = static_cast<int>(std::floor(fx));
			const int y0 = static_cast<int>(std::floor(fy));
			const float tx = fx - static_cast<float>(x0);
			const float ty = fy - static_cast<float>(y0);
			auto at = [&](int x, int y) {
				const int wx = ((x % static_cast<int>(width)) + static_cast<int>(width)) % static_cast<int>(width);
				const int wy = ((y % static_cast<int>(height)) + static_cast<int>(height)) % static_cast<int>(height);
				return alpha[static_cast<size_t>(wy) * width + static_cast<size_t>(wx)];
			};
			const float a00 = at(x0, y0);
			const float a10 = at(x0 + 1, y0);
			const float a01 = at(x0, y0 + 1);
			const float a11 = at(x0 + 1, y0 + 1);
			const float top = a00 + (a10 - a00) * tx;
			const float bottom = a01 + (a11 - a01) * tx;
			return top + (bottom - top) * ty;
		}

		std::pair<float, float> SampleNormal(float a_u, float a_v) const
		{
			if (!NormalValid()) {
				return { 0.0f, 0.0f };
			}
			const float u = Frac(a_u);
			const float v = Frac(a_v);
			const float fx = u * static_cast<float>(width) - 0.5f;
			const float fy = v * static_cast<float>(height) - 0.5f;
			const int x0 = static_cast<int>(std::floor(fx));
			const int y0 = static_cast<int>(std::floor(fy));
			const float tx = fx - static_cast<float>(x0);
			const float ty = fy - static_cast<float>(y0);
			auto at = [&](int x, int y) {
				const int wx = ((x % static_cast<int>(width)) + static_cast<int>(width)) % static_cast<int>(width);
				const int wy = ((y % static_cast<int>(height)) + static_cast<int>(height)) % static_cast<int>(height);
				const size_t index = static_cast<size_t>(wy) * width + static_cast<size_t>(wx);
				return std::pair{ nx[index], ny[index] };
			};
			const auto p00 = at(x0, y0);
			const auto p10 = at(x0 + 1, y0);
			const auto p01 = at(x0, y0 + 1);
			const auto p11 = at(x0 + 1, y0 + 1);
			const float xTop = p00.first + (p10.first - p00.first) * tx;
			const float xBottom = p01.first + (p11.first - p01.first) * tx;
			const float yTop = p00.second + (p10.second - p00.second) * tx;
			const float yBottom = p01.second + (p11.second - p01.second) * tx;
			return { xTop + (xBottom - xTop) * ty, yTop + (yBottom - yTop) * ty };
		}
	};

	HRESULT LoadKnitImageRgba8(const fs::path& a_path, DirectX::ScratchImage& a_source, DirectX::ScratchImage& a_result)
	{
		const bool isDds = _wcsicmp(a_path.extension().c_str(), L".dds") == 0;
		HRESULT hr = isDds ? DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, a_source) : DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, a_source);
		if (FAILED(hr)) {
			DirectX::ScratchImage retry;
			const HRESULT hr2 = isDds ? DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, retry) : DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, retry);
			if (FAILED(hr2)) {
				return hr2;
			}
			a_source = std::move(retry);
		}

		const auto& meta = a_source.GetMetadata();
		if (meta.format == DXGI_FORMAT_R8G8B8A8_UNORM) {
			// WIC's normal PNG/JPEG path already gives us the byte layout this function
			// wants. DirectXTex::Convert rejects same-format conversions, so copy the
			// first image (the shader only samples the top knit level for AO).
			const DirectX::Image* first = a_source.GetImage(0, 0, 0);
			if (!first) {
				return E_POINTER;
			}
			return a_result.InitializeFromImage(*first);
		}
		if (DirectX::IsCompressed(meta.format)) {
			const HRESULT decompressHr = DirectX::Decompress(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM, a_result);
			return decompressHr;
		}
		hr = DirectX::Convert(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM,
			DirectX::TEX_FILTER_DEFAULT, 0.0f, a_result);
		if (SUCCEEDED(hr)) {
			return hr;
		}
		const HRESULT fallbackHr = DirectX::Convert(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM,
			static_cast<DirectX::TEX_FILTER_FLAGS>(DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_SRGB_IN | DirectX::TEX_FILTER_SRGB_OUT),
			0.0f, a_result);
		return fallbackHr;
	}

	std::optional<KnitData> BuildKnitData(const fs::path& a_path, float a_targetStd, bool a_flipY)
	{
		DirectX::ScratchImage source;
		DirectX::ScratchImage rgba;
		if (FAILED(LoadKnitImageRgba8(a_path, source, rgba))) {
			return std::nullopt;
		}
		const DirectX::Image* image = rgba.GetImage(0, 0, 0);
		if (!image || !image->pixels || image->width < 4 || image->height < 4) {
			return std::nullopt;
		}
		const size_t width = image->width;
		const size_t height = image->height;
		const size_t pitch = image->rowPitch;
		const uint8_t* pixels = image->pixels;
		const size_t count = width * height;

		std::vector<uint8_t> nxq(count);
		std::vector<uint8_t> nyq(count);
		double sumX = 0.0;
		double sumY = 0.0;
		double sumXX = 0.0;
		double sumYY = 0.0;
		for (size_t y = 0; y < height; ++y) {
			const uint8_t* row = pixels + y * pitch;
			for (size_t x = 0; x < width; ++x) {
				const double nx = (static_cast<double>(row[x * 4 + 0]) / 255.0) * 2.0 - 1.0;
				const double ny = (static_cast<double>(row[x * 4 + 1]) / 255.0) * 2.0 - 1.0;
				sumX += nx;
				sumY += ny;
				sumXX += nx * nx;
				sumYY += ny * ny;
			}
		}
		const double meanX = sumX / static_cast<double>(count);
		const double meanY = sumY / static_cast<double>(count);
		const double stdX = std::sqrt(std::max(sumXX / static_cast<double>(count) - meanX * meanX, 0.0));
		const double stdY = std::sqrt(std::max(sumYY / static_cast<double>(count) - meanY * meanY, 0.0));
		const double measuredStd = std::max(0.5 * (stdX + stdY), 1e-4);
		const double gain = std::clamp(static_cast<double>(a_targetStd) / measuredStd, 0.05, 20.0);

		for (size_t y = 0; y < height; ++y) {
			const uint8_t* row = pixels + y * pitch;
			for (size_t x = 0; x < width; ++x) {
				double nx = (static_cast<double>(row[x * 4 + 0]) / 255.0) * 2.0 - 1.0;
				double ny = (static_cast<double>(row[x * 4 + 1]) / 255.0) * 2.0 - 1.0;
				nx *= gain;
				ny = (a_flipY ? -ny : ny) * gain;
				nxq[y * width + x] = static_cast<uint8_t>(std::clamp(nx * 0.5 + 0.5, 0.0, 1.0) * 255.0 + 0.5);
				nyq[y * width + x] = static_cast<uint8_t>(std::clamp(ny * 0.5 + 0.5, 0.0, 1.0) * 255.0 + 0.5);
			}
		}

		std::vector<float> curvature(count, 0.0f);
		double sumSq = 0.0;
		auto readNx = [&](size_t x, size_t y) {
			return static_cast<float>(nxq[y * width + x]) / 255.0f * 2.0f - 1.0f;
		};
		auto readNy = [&](size_t x, size_t y) {
			return static_cast<float>(nyq[y * width + x]) / 255.0f * 2.0f - 1.0f;
		};
		for (size_t y = 0; y < height; ++y) {
			const size_t yPrev = (y + height - 1) % height;
			const size_t yNext = (y + 1) % height;
			for (size_t x = 0; x < width; ++x) {
				const size_t xPrev = (x + width - 1) % width;
				const size_t xNext = (x + 1) % width;
				const float curv = -0.5f * ((readNx(xNext, y) - readNx(xPrev, y)) + (readNy(x, yNext) - readNy(x, yPrev)));
				curvature[y * width + x] = curv;
				sumSq += static_cast<double>(curv) * static_cast<double>(curv);
			}
		}
		const double rms = std::sqrt(sumSq / static_cast<double>(count));
		const double amplitude = std::clamp(static_cast<double>(a_targetStd) / 0.25, 0.25, 1.5);
		KnitData result;
		result.width = width;
		result.height = height;
		result.alpha.resize(count);
		result.nx.resize(count);
		result.ny.resize(count);
		for (size_t i = 0; i < count; ++i) {
			const float curv = curvature[i];
			const float ao = rms > 1e-8 ? static_cast<float>(std::clamp(static_cast<double>(curv) / (rms * 1.5) * amplitude, 0.0, 1.0)) : 0.0f;
			const uint8_t alphaByte = static_cast<uint8_t>(ao * 255.0f + 0.5f);
			result.alpha[i] = static_cast<float>(alphaByte) / 255.0f;
			result.nx[i] = static_cast<float>(nxq[i]) / 255.0f * 2.0f - 1.0f;
			result.ny[i] = static_cast<float>(nyq[i]) / 255.0f * 2.0f - 1.0f;
		}
		return result;
	}

	// ---------------------------------------------------------------------------------------------------------
	// DDS + PNG output
	// ---------------------------------------------------------------------------------------------------------

	struct GpuContext
	{
		ID3D11Device* device = nullptr;
		~GpuContext()
		{
			if (device) {
				device->Release();
			}
		}
	};

	GpuContext CreateGpuContext(bool a_enabled)
	{
		GpuContext result;
		if (!a_enabled) {
			return result;
		}
		const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
		D3D_FEATURE_LEVEL level{};
		HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
			&result.device, &level, nullptr);
		if (FAILED(hr)) {
			result.device = nullptr;
			hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
				&result.device, &level, nullptr);
			if (FAILED(hr)) {
				result.device = nullptr;
			}
		}
		return result;
	}

	std::string FormatName(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_BC1_UNORM:
			return "BC1_UNORM";
		case DXGI_FORMAT_BC1_UNORM_SRGB:
			return "BC1_UNORM_SRGB";
		case DXGI_FORMAT_BC2_UNORM:
			return "BC2_UNORM";
		case DXGI_FORMAT_BC2_UNORM_SRGB:
			return "BC2_UNORM_SRGB";
		case DXGI_FORMAT_BC3_UNORM:
			return "BC3_UNORM";
		case DXGI_FORMAT_BC3_UNORM_SRGB:
			return "BC3_UNORM_SRGB";
		case DXGI_FORMAT_BC4_UNORM:
			return "BC4_UNORM";
		case DXGI_FORMAT_BC5_UNORM:
			return "BC5_UNORM";
		case DXGI_FORMAT_BC6H_UF16:
			return "BC6H_UF16";
		case DXGI_FORMAT_BC7_UNORM:
			return "BC7_UNORM";
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return "BC7_UNORM_SRGB";
		case DXGI_FORMAT_R8G8B8A8_UNORM:
			return "R8G8B8A8_UNORM";
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			return "R8G8B8A8_UNORM_SRGB";
		case DXGI_FORMAT_B8G8R8A8_UNORM:
			return "B8G8R8A8_UNORM";
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			return "B8G8R8A8_UNORM_SRGB";
		default:
			return "DXGI_FORMAT_" + std::to_string(static_cast<int>(a_format));
		}
	}

	bool FormatSupportsBakedAlpha(DXGI_FORMAT a_format)
	{
		// Per the observed BaseColor bake rules, BC1 keeps BC1 and discards the calculated
		// alpha, even though DXGI officially has a 1-bit BC1 alpha mode.
		if (a_format == DXGI_FORMAT_BC1_TYPELESS || a_format == DXGI_FORMAT_BC1_UNORM || a_format == DXGI_FORMAT_BC1_UNORM_SRGB) {
			return false;
		}
		return DirectX::HasAlpha(a_format);
	}

	struct LoadedTexture
	{
		DirectX::ScratchImage source;
		DirectX::TexMetadata metadata{};
		DirectX::DDSMetaData ddsMetadata{};
	};

	LoadedTexture LoadDds(const fs::path& a_path)
	{
		LoadedTexture loaded;
		const HRESULT hr = DirectX::LoadFromDDSFileEx(a_path.c_str(), DirectX::DDS_FLAGS_NONE, &loaded.metadata, &loaded.ddsMetadata, loaded.source);
		if (FAILED(hr)) {
			char buffer[64];
			std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(hr));
			throw std::runtime_error("failed to load source DDS '" + PathToUtf8(a_path) + "' (" + buffer + ")");
		}
		if (loaded.metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || loaded.metadata.arraySize != 1 || loaded.metadata.depth != 1) {
			throw std::runtime_error("source texture is not a single 2D texture: " + PathToUtf8(a_path));
		}
		if (loaded.metadata.mipLevels == 0) {
			loaded.metadata.mipLevels = 1;
		}
		return loaded;
	}

	DirectX::ScratchImage DecodeTopToLinear(const LoadedTexture& a_source)
	{
		const DirectX::Image* top = a_source.source.GetImage(0, 0, 0);
		if (!top) {
			throw std::runtime_error("source has no top mip image");
		}
		DirectX::ScratchImage decoded;
		const DirectX::Image* decodedImage = top;
		if (DirectX::IsCompressed(top->format)) {
			const HRESULT hr = DirectX::Decompress(*top, DXGI_FORMAT_UNKNOWN, decoded);
			if (FAILED(hr)) {
				char buffer[64];
				std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(hr));
				throw std::runtime_error(std::string("BC decompress failed (") + buffer + ")");
			}
			decodedImage = decoded.GetImage(0, 0, 0);
			if (!decodedImage) {
				throw std::runtime_error("decompressed source has no image");
			}
		}
		if (decodedImage->format == DXGI_FORMAT_R32G32B32A32_FLOAT) {
			DirectX::ScratchImage linearCopy;
			const HRESULT copyHr = linearCopy.InitializeFromImage(*decodedImage);
			if (FAILED(copyHr)) {
				throw std::runtime_error("cannot copy linear source image (" + HexHr(copyHr) + ")");
			}
			return linearCopy;
		}
		DirectX::ScratchImage linear;
		const HRESULT hr = DirectX::Convert(*decodedImage, DXGI_FORMAT_R32G32B32A32_FLOAT, DirectX::TEX_FILTER_DEFAULT, 0.0f, linear);
		if (FAILED(hr)) {
			char buffer[64];
			std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(hr));
			throw std::runtime_error(std::string("linear float conversion failed (") + buffer + ")");
		}
		return linear;
	}

	void BakePixels(DirectX::ScratchImage& a_linear, const BakeParams& a_params, const KnitData* a_knitAo, bool a_sourceHasAlpha)
	{
		DirectX::Image* image = const_cast<DirectX::Image*>(a_linear.GetImage(0, 0, 0));
		if (!image || !image->pixels) {
			throw std::runtime_error("linear image has no pixels");
		}
		const size_t width = image->width;
		const size_t height = image->height;
		const size_t pitch = image->rowPitch;
		const float coverage = Saturate(a_params.tintOverride);
		const float alphaDriven = Saturate(a_params.alphaDrivenTint);
		const float transparency = Saturate(a_params.transparency);
		const float tintSaturation = Saturate(a_params.tintSaturation);
		const float tintColorValue = Saturate(a_params.tintColorValue);
		const float knitStrength = Saturate(a_params.knitStrength);
		const float aoStrength = Saturate(a_params.aoStrength);
		const float knitScale = std::max(a_params.knitScale, 0.01f);
		const float rotationRadians = a_params.knitRotation * 3.14159265358979323846f / 180.0f;
		const float rotSin = std::sin(rotationRadians);
		const float rotCos = std::cos(rotationRadians);
		const float hueAngle = a_params.tintHue * 2.0f * 3.14159265358979323846f;
		const float hueCos = std::cos(hueAngle);
		const float hueSin = std::sin(hueAngle);
		const Float3 greyAxis{ 0.57735027f, 0.57735027f, 0.57735027f };
		const Float3 hueUnit = HueUnit(a_params.tintHue);
		const Float3 target = Mul(Lerp({ 1.0f, 1.0f, 1.0f }, hueUnit, tintSaturation), tintColorValue);

		for (size_t y = 0; y < height; ++y) {
			float* row = reinterpret_cast<float*>(image->pixels + y * pitch);
			for (size_t x = 0; x < width; ++x) {
				float* pixel = row + x * 4;
				const Float3 base{ pixel[0], pixel[1], pixel[2] };
				const float sourceAlpha = Saturate(pixel[3]);
				const float drivenAlpha = sourceAlpha * (1.0f - transparency);
				const float alphaMask = 1.0f + (drivenAlpha - 1.0f) * alphaDriven;
				const float effectiveCoverage = coverage * alphaMask;
				Float3 tinted = base;
				if (effectiveCoverage > 0.0f) {
					const float luma = Dot(base, { 0.2126f, 0.7152f, 0.0722f });
					tinted = Lerp({ luma, luma, luma }, base, tintSaturation);
					tinted = Add(Add(Mul(tinted, hueCos), Mul(Cross(greyAxis, tinted), hueSin)), Mul(greyAxis, Dot(greyAxis, tinted) * (1.0f - hueCos)));
					tinted = Lerp(tinted, target, effectiveCoverage);
				}
				tinted = { std::max(tinted.x, 0.0f), std::max(tinted.y, 0.0f), std::max(tinted.z, 0.0f) };

				if (a_knitAo && a_knitAo->Valid() && knitStrength > 0.0f && aoStrength > 0.0f) {
					const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
					const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
					const float knitU = u * knitScale;
					const float knitV = v * knitScale;
					const float rotatedU = rotCos * knitU - rotSin * knitV;
					const float rotatedV = rotSin * knitU + rotCos * knitV;
					const float ao = a_knitAo->Sample(rotatedU, rotatedV);
					const float t = Saturate(Saturate(ao * knitStrength) * aoStrength);
					const float darken = 1.0f - t;
					tinted = Mul(tinted, darken);
				}

				pixel[0] = tinted.x;
				pixel[1] = tinted.y;
				pixel[2] = tinted.z;
				pixel[3] = a_sourceHasAlpha ? ApplyOpacity(sourceAlpha, a_params) : 1.0f;
			}
		}
	}

	DirectX::ScratchImage ResizeLinearTop(const DirectX::ScratchImage& a_linear, int a_previewSize)
	{
		const DirectX::Image* top = a_linear.GetImage(0, 0, 0);
		if (!top) {
			throw std::runtime_error("linear image has no top level");
		}
		const size_t maxDim = std::max(top->width, top->height);
		if (a_previewSize <= 0 || maxDim <= static_cast<size_t>(a_previewSize)) {
			return {};
		}
		const double scale = static_cast<double>(a_previewSize) / static_cast<double>(maxDim);
		const size_t newWidth = std::max<size_t>(1, static_cast<size_t>(std::llround(static_cast<double>(top->width) * scale)));
		const size_t newHeight = std::max<size_t>(1, static_cast<size_t>(std::llround(static_cast<double>(top->height) * scale)));
		DirectX::ScratchImage resized;
		const HRESULT hr = DirectX::Resize(*top, newWidth, newHeight, DirectX::TEX_FILTER_LINEAR, resized);
		if (FAILED(hr)) {
			char buffer[64];
			std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(hr));
			throw std::runtime_error(std::string("preview resize failed (") + buffer + ")");
		}
		return resized;
	}

	std::string HexHr(HRESULT a_hr);

	void SavePngPreview(const DirectX::Image& a_linearImage, const fs::path& a_path)
	{
		DirectX::ScratchImage converted;
		const HRESULT hr = DirectX::Convert(a_linearImage, DXGI_FORMAT_R8G8B8A8_UNORM,
			static_cast<DirectX::TEX_FILTER_FLAGS>(DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_SRGB_OUT), 0.0f, converted);
		if (FAILED(hr)) {
			char buffer[64];
			std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(hr));
			throw std::runtime_error(std::string("PNG color conversion failed (") + buffer + ")");
		}
		EnsureParentDirectory(a_path);
		const DirectX::Image* png = converted.GetImage(0, 0, 0);
		if (!png) {
			throw std::runtime_error("PNG conversion produced no image");
		}
		const HRESULT saveHr = DirectX::SaveToWICFile(*png, DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), a_path.c_str());
		if (FAILED(saveHr)) {
			char buffer[64];
			std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(saveHr));
			throw std::runtime_error("failed to save PNG preview '" + PathToUtf8(a_path) + "' (" + buffer + ")");
		}
	}

	void SaveNormalPngPreview(const DirectX::Image& a_encodedImage, const fs::path& a_path)
	{
		DirectX::ScratchImage converted;
		const HRESULT hr = DirectX::Convert(a_encodedImage, DXGI_FORMAT_R8G8B8A8_UNORM,
			DirectX::TEX_FILTER_DEFAULT, 0.0f, converted);
		if (FAILED(hr)) {
			throw std::runtime_error("normal PNG conversion failed (" + HexHr(hr) + ")");
		}
		EnsureParentDirectory(a_path);
		const DirectX::Image* png = converted.GetImage(0, 0, 0);
		if (!png) {
			throw std::runtime_error("normal PNG conversion produced no image");
		}
		const HRESULT saveHr = DirectX::SaveToWICFile(*png, DirectX::WIC_FLAGS_NONE, DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG), a_path.c_str());
		if (FAILED(saveHr)) {
			throw std::runtime_error("failed to save normal PNG preview '" + PathToUtf8(a_path) + "' (" + HexHr(saveHr) + ")");
		}
	}

	void RenormalizeNormalMipChain(DirectX::ScratchImage& a_chain)
	{
		const DirectX::TexMetadata& meta = a_chain.GetMetadata();
		for (size_t mip = 0; mip < meta.mipLevels; ++mip) {
			DirectX::Image* image = const_cast<DirectX::Image*>(a_chain.GetImage(mip, 0, 0));
			if (!image || !image->pixels || image->format != DXGI_FORMAT_R32G32B32A32_FLOAT) {
				continue;
			}
			for (size_t y = 0; y < image->height; ++y) {
				float* row = reinterpret_cast<float*>(image->pixels + y * image->rowPitch);
				for (size_t x = 0; x < image->width; ++x) {
					float* pixel = row + x * 4;
					float nx = pixel[0] * 2.0f - 1.0f;
					float ny = pixel[1] * 2.0f - 1.0f;
					const float nz = std::max(pixel[2] * 2.0f - 1.0f, 0.0f);
					const float length = std::sqrt(nx * nx + ny * ny + nz * nz);
					if (length > 1e-6f) {
						nx /= length;
						ny /= length;
						const float outZ = nz / length;
						pixel[0] = nx * 0.5f + 0.5f;
						pixel[1] = ny * 0.5f + 0.5f;
						pixel[2] = outZ * 0.5f + 0.5f;
					}
				}
			}
		}
	}

	struct BakeResult
	{
		json result;
		bool success = false;
	};

	std::string HexHr(HRESULT a_hr)
	{
		char buffer[32];
		std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(a_hr));
		return buffer;
	}

	BakeResult BakeTexture(
		const TextureResolver& a_resolver,
		const BakeParams& a_params,
		const KnitData* a_knitAo,
		const std::wstring& a_virtualPath,
		const fs::path& a_ddsDir,
		const fs::path& a_previewDir,
		const std::wstring& a_previewStem,
		int a_previewSize,
		GpuContext& a_gpu,
		bool a_useGpu)
	{
		BakeResult outcome;
		json result;
		try {
			const std::wstring normalized = NormalizeVirtualPath(a_virtualPath);
			result["sourceVirtual"] = WideToUtf8(a_virtualPath);
			const std::optional<fs::path> sourcePath = a_resolver.Resolve(normalized);
			if (!sourcePath) {
				throw std::runtime_error("texture was not found in MO2 overwrite/mods/game Data: " + WideToUtf8(normalized));
			}
			result["sourceResolved"] = PathToUtf8(*sourcePath);

			LoadedTexture loaded = LoadDds(*sourcePath);
			const DXGI_FORMAT targetFormat = loaded.metadata.format;
			if (DirectX::IsTypeless(targetFormat)) {
				throw std::runtime_error("source DXGI format is typeless: " + FormatName(targetFormat));
			}
			const bool alphaSupported = FormatSupportsBakedAlpha(targetFormat);
			const bool premultiplied = loaded.metadata.IsPMAlpha();

			DirectX::ScratchImage linear = DecodeTopToLinear(loaded);
			BakePixels(linear, a_params, a_knitAo, alphaSupported);

			const fs::path ddsRelative(normalized);
			const fs::path ddsPath = a_ddsDir / ddsRelative;
			const fs::path previewPath = a_previewDir / (a_previewStem + L".png");
			EnsureParentDirectory(ddsPath);
			EnsureParentDirectory(previewPath);

			const DirectX::Image* top = linear.GetImage(0, 0, 0);
			if (!top) {
				throw std::runtime_error("linear image has no top image");
			}
			DirectX::ScratchImage resized = ResizeLinearTop(linear, a_previewSize);
			const DirectX::Image* previewImage = resized.GetImage(0, 0, 0) ? resized.GetImage(0, 0, 0) : top;
			SavePngPreview(*previewImage, previewPath);

			const size_t requestedMips = std::max<size_t>(1, loaded.metadata.mipLevels);
			DirectX::ScratchImage chain;
			if (requestedMips > 1) {
				const HRESULT mipHr = DirectX::GenerateMipMaps(*top, DirectX::TEX_FILTER_FANT, requestedMips, chain, false);
				if (FAILED(mipHr)) {
					throw std::runtime_error("mipmap generation failed (" + HexHr(mipHr) + ")");
				}
			} else {
				chain = std::move(linear);
			}

			DirectX::ScratchImage encoded;
			const bool sRGBOutput = DirectX::IsSRGB(targetFormat);
			if (DirectX::IsCompressed(targetFormat)) {
				const bool preferGpu = a_useGpu && a_gpu.device && (targetFormat == DXGI_FORMAT_BC7_UNORM || targetFormat == DXGI_FORMAT_BC7_UNORM_SRGB || targetFormat == DXGI_FORMAT_BC6H_UF16 || targetFormat == DXGI_FORMAT_BC6H_SF16);
				HRESULT compressHr = E_FAIL;
				if (preferGpu) {
					const DirectX::TEX_COMPRESS_FLAGS gpuFlags = sRGBOutput ? DirectX::TEX_COMPRESS_SRGB_OUT : DirectX::TEX_COMPRESS_DEFAULT;
					compressHr = DirectX::Compress(a_gpu.device, chain.GetImages(), chain.GetImageCount(), chain.GetMetadata(),
						targetFormat, gpuFlags, 1.0f, encoded);
					if (SUCCEEDED(compressHr)) {
						result["gpuCompression"] = true;
					} else {
						encoded.Release();
					}
				}
				if (FAILED(compressHr)) {
					DirectX::TEX_COMPRESS_FLAGS cpuFlags = static_cast<DirectX::TEX_COMPRESS_FLAGS>(
						DirectX::TEX_COMPRESS_PARALLEL | (sRGBOutput ? DirectX::TEX_COMPRESS_SRGB_OUT : DirectX::TEX_COMPRESS_DEFAULT));
					compressHr = DirectX::Compress(chain.GetImages(), chain.GetImageCount(), chain.GetMetadata(), targetFormat, cpuFlags,
						DirectX::TEX_THRESHOLD_DEFAULT, encoded);
					if (SUCCEEDED(compressHr)) {
						result["gpuCompression"] = false;
					}
				}
				if (FAILED(compressHr)) {
					throw std::runtime_error("DDS compression failed (" + HexHr(compressHr) + ")");
				}
			} else {
				const HRESULT convertHr = DirectX::Convert(chain.GetImages(), chain.GetImageCount(), chain.GetMetadata(), targetFormat,
					DirectX::TEX_FILTER_DEFAULT, 0.0f, encoded);
				if (FAILED(convertHr)) {
					throw std::runtime_error("DDS format conversion failed (" + HexHr(convertHr) + ")");
				}
			}

			DirectX::TexMetadata outputMeta = encoded.GetMetadata();
			outputMeta.miscFlags = loaded.metadata.miscFlags;
			outputMeta.miscFlags2 = loaded.metadata.miscFlags2;
			const DirectX::DDS_FLAGS ddsFlags = loaded.ddsMetadata.IsDX10() ? DirectX::DDS_FLAGS_FORCE_DX10_EXT : DirectX::DDS_FLAGS_NONE;
			const HRESULT saveHr = DirectX::SaveToDDSFile(encoded.GetImages(), encoded.GetImageCount(), outputMeta, ddsFlags, ddsPath.c_str());
			if (FAILED(saveHr)) {
				throw std::runtime_error("failed to save DDS '" + PathToUtf8(ddsPath) + "' (" + HexHr(saveHr) + ")");
			}

			result["dds"] = GenericPathUtf8(ddsPath.lexically_relative(a_ddsDir.parent_path()));
			result["preview"] = GenericPathUtf8(previewPath.lexically_relative(a_previewDir.parent_path()));
			result["format"] = FormatName(targetFormat);
			result["width"] = loaded.metadata.width;
			result["height"] = loaded.metadata.height;
			result["mipLevels"] = encoded.GetMetadata().mipLevels;
			result["alphaBaked"] = alphaSupported;
			result["aoApplied"] = a_knitAo && a_knitAo->Valid() && a_params.knitStrength > 0.0f && a_params.aoStrength > 0.0f;
			result["premultipliedSource"] = premultiplied;
			outcome.success = true;
			outcome.result = std::move(result);
		} catch (const std::exception& e) {
			result["error"] = e.what();
			outcome.success = false;
			outcome.result = std::move(result);
		}
		return outcome;
	}

	BakeResult BakeNormalTexture(
		const TextureResolver& a_resolver,
		const BakeParams& a_params,
		const KnitData* a_knit,
		const std::wstring& a_virtualPath,
		const fs::path& a_ddsDir,
		const fs::path& a_previewDir,
		const std::wstring& a_previewStem,
		int a_previewSize,
		GpuContext& a_gpu,
		bool a_useGpu)
	{
		BakeResult outcome;
		json result;
		try {
			const std::wstring normalized = NormalizeVirtualPath(a_virtualPath);
			result["sourceVirtual"] = WideToUtf8(a_virtualPath);
			const std::optional<fs::path> sourcePath = a_resolver.Resolve(normalized);
			if (!sourcePath) {
				throw std::runtime_error("normal texture was not found in MO2 overwrite/mods/game Data: " + WideToUtf8(normalized));
			}
			result["sourceResolved"] = PathToUtf8(*sourcePath);

			LoadedTexture loaded = LoadDds(*sourcePath);
			const DXGI_FORMAT targetFormat = loaded.metadata.format;
			if (DirectX::IsTypeless(targetFormat)) {
				throw std::runtime_error("source DXGI format is typeless: " + FormatName(targetFormat));
			}
			const bool bc5Unorm = targetFormat == DXGI_FORMAT_BC5_UNORM;
			const bool bc5Snorm = targetFormat == DXGI_FORMAT_BC5_SNORM;
			const bool reconstructZ = bc5Unorm || bc5Snorm;

			DirectX::ScratchImage linear = DecodeTopToLinear(loaded);
			DirectX::Image* top = const_cast<DirectX::Image*>(linear.GetImage(0, 0, 0));
			if (!top || !top->pixels || top->format != DXGI_FORMAT_R32G32B32A32_FLOAT) {
				throw std::runtime_error("normal image has no R32G32B32A32_FLOAT top level");
			}

			const float normalStrength = Saturate(a_params.normalStrength);
			const float knitStrength = Saturate(a_params.knitStrength);
			const bool weaveNormal = a_knit && a_knit->NormalValid() && knitStrength > 0.0f;
			const float knitScale = std::max(a_params.knitScale, 0.01f);
			const float rotationRadians = a_params.knitRotation * 3.14159265358979323846f / 180.0f;
			const float rotSin = std::sin(rotationRadians);
			const float rotCos = std::cos(rotationRadians);
			const size_t width = top->width;
			const size_t height = top->height;
			const size_t pitch = top->rowPitch;

			for (size_t y = 0; y < height; ++y) {
				float* row = reinterpret_cast<float*>(top->pixels + y * pitch);
				for (size_t x = 0; x < width; ++x) {
					float* pixel = row + x * 4;
					const float sourceAlpha = Saturate(pixel[3]);
					float baseX = bc5Snorm ? pixel[0] : pixel[0] * 2.0f - 1.0f;
					float baseY = bc5Snorm ? pixel[1] : pixel[1] * 2.0f - 1.0f;
					float baseZ = reconstructZ ? std::sqrt(std::max(1.0f - baseX * baseX - baseY * baseY, 0.0f)) : pixel[2] * 2.0f - 1.0f;
					const float baseLength = std::sqrt(baseX * baseX + baseY * baseY + baseZ * baseZ);
					if (baseLength > 1e-6f) {
						baseX /= baseLength;
						baseY /= baseLength;
						baseZ /= baseLength;
					}

					// Match Stocking's normal path: normalize(lerp(N, sampledNormal, normalStrength)),
					// then add the weave to the geometric frame and finally normalize(N + tilt).
					const float interpolatedZ = normalStrength * baseZ + (1.0f - normalStrength);
					const float mappedLength = std::sqrt(normalStrength * normalStrength * (baseX * baseX + baseY * baseY) +
														 interpolatedZ * interpolatedZ);
					float tangent = normalStrength * baseX / mappedLength;
					float bitangent = normalStrength * baseY / mappedLength;

					if (weaveNormal) {
						const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
						const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
						const float knitU = u * knitScale;
						const float knitV = v * knitScale;
						const float rotatedU = rotCos * knitU - rotSin * knitV;
						const float rotatedV = rotSin * knitU + rotCos * knitV;
						const auto [weaveX, weaveY] = a_knit->SampleNormal(rotatedU, rotatedV);
						// The shader adds side * weave.x + fibre * weave.y:
						// X is bitangent (side), Y is tangent (fibre).
						tangent += knitStrength * weaveY;
						bitangent += knitStrength * weaveX;
					}

					const float finalLength = std::sqrt(tangent * tangent + bitangent * bitangent + 1.0f);
					pixel[0] = (tangent / finalLength) * 0.5f + 0.5f;
					pixel[1] = (bitangent / finalLength) * 0.5f + 0.5f;
					pixel[2] = (1.0f / finalLength) * 0.5f + 0.5f;
					pixel[3] = sourceAlpha;
				}
			}

			const fs::path ddsRelative(normalized);
			const fs::path ddsPath = a_ddsDir / ddsRelative;
			const fs::path previewPath = a_previewDir / (a_previewStem + L".png");
			EnsureParentDirectory(ddsPath);
			EnsureParentDirectory(previewPath);

			DirectX::ScratchImage resized = ResizeLinearTop(linear, a_previewSize);
			const DirectX::Image* previewImage = resized.GetImage(0, 0, 0) ? resized.GetImage(0, 0, 0) : top;
			SaveNormalPngPreview(*previewImage, previewPath);

			const size_t requestedMips = std::max<size_t>(1, loaded.metadata.mipLevels);
			DirectX::ScratchImage chain;
			if (requestedMips > 1) {
				const HRESULT mipHr = DirectX::GenerateMipMaps(*top, DirectX::TEX_FILTER_FANT, requestedMips, chain, false);
				if (FAILED(mipHr)) {
					throw std::runtime_error("normal mipmap generation failed (" + HexHr(mipHr) + ")");
				}
			} else {
				chain = std::move(linear);
			}
			RenormalizeNormalMipChain(chain);

			DirectX::ScratchImage encoded;
			const bool sRGBOutput = DirectX::IsSRGB(targetFormat);
			if (DirectX::IsCompressed(targetFormat)) {
				const bool preferGpu = a_useGpu && a_gpu.device &&
				                       (targetFormat == DXGI_FORMAT_BC7_UNORM || targetFormat == DXGI_FORMAT_BC7_UNORM_SRGB ||
										   targetFormat == DXGI_FORMAT_BC6H_UF16 || targetFormat == DXGI_FORMAT_BC6H_SF16);
				HRESULT compressHr = E_FAIL;
				if (preferGpu) {
					const DirectX::TEX_COMPRESS_FLAGS gpuFlags = sRGBOutput ? DirectX::TEX_COMPRESS_SRGB_OUT : DirectX::TEX_COMPRESS_DEFAULT;
					compressHr = DirectX::Compress(a_gpu.device, chain.GetImages(), chain.GetImageCount(), chain.GetMetadata(),
						targetFormat, gpuFlags, 1.0f, encoded);
					if (SUCCEEDED(compressHr)) {
						result["gpuCompression"] = true;
					} else {
						encoded.Release();
					}
				}
				if (FAILED(compressHr)) {
					const DirectX::TEX_COMPRESS_FLAGS cpuFlags = static_cast<DirectX::TEX_COMPRESS_FLAGS>(
						DirectX::TEX_COMPRESS_PARALLEL | (sRGBOutput ? DirectX::TEX_COMPRESS_SRGB_OUT : DirectX::TEX_COMPRESS_DEFAULT));
					compressHr = DirectX::Compress(chain.GetImages(), chain.GetImageCount(), chain.GetMetadata(), targetFormat, cpuFlags,
						DirectX::TEX_THRESHOLD_DEFAULT, encoded);
					if (SUCCEEDED(compressHr)) {
						result["gpuCompression"] = false;
					}
				}
				if (FAILED(compressHr)) {
					throw std::runtime_error("normal DDS compression failed (" + HexHr(compressHr) + ")");
				}
			} else {
				const HRESULT convertHr = DirectX::Convert(chain.GetImages(), chain.GetImageCount(), chain.GetMetadata(), targetFormat,
					DirectX::TEX_FILTER_DEFAULT, 0.0f, encoded);
				if (FAILED(convertHr)) {
					throw std::runtime_error("normal DDS format conversion failed (" + HexHr(convertHr) + ")");
				}
			}

			DirectX::TexMetadata outputMeta = encoded.GetMetadata();
			outputMeta.miscFlags = loaded.metadata.miscFlags;
			outputMeta.miscFlags2 = loaded.metadata.miscFlags2;
			const DirectX::DDS_FLAGS ddsFlags = loaded.ddsMetadata.IsDX10() ? DirectX::DDS_FLAGS_FORCE_DX10_EXT : DirectX::DDS_FLAGS_NONE;
			const HRESULT saveHr = DirectX::SaveToDDSFile(encoded.GetImages(), encoded.GetImageCount(), outputMeta, ddsFlags, ddsPath.c_str());
			if (FAILED(saveHr)) {
				throw std::runtime_error("failed to save normal DDS '" + PathToUtf8(ddsPath) + "' (" + HexHr(saveHr) + ")");
			}

			result["mapType"] = "normal";
			result["dds"] = GenericPathUtf8(ddsPath.lexically_relative(a_ddsDir.parent_path()));
			result["preview"] = GenericPathUtf8(previewPath.lexically_relative(a_previewDir.parent_path()));
			result["format"] = FormatName(targetFormat);
			result["width"] = loaded.metadata.width;
			result["height"] = loaded.metadata.height;
			result["mipLevels"] = encoded.GetMetadata().mipLevels;
			result["normalStrength"] = normalStrength;
			result["knitStrength"] = knitStrength;
			result["weaveNormalApplied"] = weaveNormal;
			result["sourceZReconstructed"] = reconstructZ;
			result["premultipliedSource"] = loaded.metadata.IsPMAlpha();
			outcome.success = true;
			outcome.result = std::move(result);
		} catch (const std::exception& e) {
			result["mapType"] = "normal";
			result["error"] = e.what();
			outcome.success = false;
			outcome.result = std::move(result);
		}
		return outcome;
	}

	std::vector<std::wstring> ReadNormalTexturePaths(const json& a_equipment)
	{
		std::vector<std::wstring> normals;
		if (a_equipment.contains("normalTextures") && a_equipment["normalTextures"].is_array()) {
			for (const auto& value : a_equipment["normalTextures"]) {
				if (value.is_string()) {
					std::wstring normal = Utf8ToWide(value.get<std::string>());
					if (!IsExcludedSkinTexture(normal)) {
						normals.push_back(std::move(normal));
					}
				}
			}
		}
		return normals;
	}

	std::vector<std::wstring> FallbackNormalTexturePaths(const TextureResolver& a_resolver, const std::vector<std::wstring>& a_baseTextures)
	{
		std::vector<std::wstring> result;
		std::set<std::wstring> seen;
		for (const std::wstring& baseVirtual : a_baseTextures) {
			std::wstring normalized;
			try {
				normalized = NormalizeVirtualPath(baseVirtual);
			} catch (const std::exception&) {
				continue;
			}
			const fs::path basePath(normalized);
			const std::wstring lowerStem = ToLower(basePath.stem().wstring());
			const fs::path parent = basePath.parent_path();
			const std::wstring extension = basePath.extension().empty() ? L".dds" : basePath.extension().wstring();
			std::vector<std::wstring> candidateStems;
			if (lowerStem.size() > 2 && lowerStem.ends_with(L"_d")) {
				candidateStems.push_back(basePath.stem().wstring().substr(0, basePath.stem().wstring().size() - 2) + L"_n");
			}
			candidateStems.push_back(basePath.stem().wstring() + L"_n");
			candidateStems.push_back(basePath.stem().wstring() + L"_msn");
			candidateStems.push_back(basePath.stem().wstring() + L"_normal");
			for (const std::wstring& candidateStem : candidateStems) {
				const std::wstring candidate = (parent / (candidateStem + extension)).wstring();
				if (seen.contains(ToLower(candidate))) {
					continue;
				}
				if (a_resolver.Resolve(candidate)) {
					seen.insert(ToLower(candidate));
					result.push_back(candidate);
					break;
				}
			}
		}
		return result;
	}

	std::vector<std::wstring> NormalTexturePathsForJob(
		const json& a_equipment,
		const TextureResolver& a_resolver,
		const std::vector<std::wstring>& a_baseTextures)
	{
		std::vector<std::wstring> normals = ReadNormalTexturePaths(a_equipment);
		if (normals.empty()) {
			normals = FallbackNormalTexturePaths(a_resolver, a_baseTextures);
		}
		return normals;
	}

	// ---------------------------------------------------------------------------------------------------------
	// Job processing
	// ---------------------------------------------------------------------------------------------------------

	std::wstring CandidatePreviewStem(const std::wstring& a_virtualPath)
	{
		const std::wstring normalized = NormalizeVirtualPath(a_virtualPath);
		const fs::path path(normalized);
		const std::wstring stem = path.stem().wstring();
		return stem.empty() ? path.filename().wstring() : stem;
	}

	bool MatchesFilters(const Options& a_options, const std::wstring& a_virtualPath)
	{
		if (!a_options.only.empty()) {
			bool any = false;
			for (const auto& filter : a_options.only) {
				if (ContainsNoCase(a_virtualPath, filter)) {
					any = true;
					break;
				}
			}
			if (!any) {
				return false;
			}
		}
		for (const auto& filter : a_options.exclude) {
			if (ContainsNoCase(a_virtualPath, filter)) {
				return false;
			}
		}
		return true;
	}

	json ProcessJob(
		const fs::path& a_jobPath,
		const Options& a_options,
		const fs::path& a_outDir,
		const TextureResolver& a_resolver,
		GpuContext& a_gpu)
	{
		json manifest;
		manifest["schemaVersion"] = 1;
		manifest["kind"] = "StockingMaterialBakeResult";
		manifest["tool"] = { { "name", WideToUtf8(kToolName) }, { "version", WideToUtf8(kToolVersion) } };
		manifest["jobFile"] = PathToUtf8(a_jobPath);
		manifest["baseColorRules"] = {
			{ "colorSpace", "linear RGB; sRGB source formats are decoded with DirectXTex and re-encoded on output" },
			{ "color", "ApplyBaseColor: coverage, alpha-driven tint, hue/saturation/brightness (Multiply only)" },
			{ "ao", "custom weave AO (curvature mask) multiplied into RGB; AO does not enter alpha" },
			{ "alpha", "ApplyOpacity(sourceAlpha, Transparency, OverallOpacity) for alpha-capable formats; BC1 keeps BC1 and discards computed alpha" },
			{ "mips", "source mip count preserved; lower levels regenerated from the baked top level" },
			{ "runtime", "no lighting, specular, anisotropy, glossiness, fine weight, fibre rotation or thickness is baked" }
		};
		manifest["normalMapRules"] = {
			{ "mapSpace", "tangent-space normal map; source format, dimensions and mip count preserved" },
			{ "base", "source normal normalized, lerped toward geometric N by NormalStrength" },
			{ "weave", "custom weave normal added in the geometric frame: shader X -> bitangent, Y -> tangent" },
			{ "composition", "normalize(N + tilt) baked back into RGB; Z is a unit-normal Z" },
			{ "alpha", "source alpha preserved; BC5 source Z reconstructed and compressed back to BC5" },
			{ "runtime", "source alpha and all lighting parameters remain outside the normal map" }
		};

		const std::string jobText = ReadTextFile(a_jobPath);
		std::string jobHash;
		std::wstring jobHashError;
		if (!Sha256File(a_jobPath, jobHash, jobHashError)) {
			throw std::runtime_error("cannot hash bake job '" + PathToUtf8(a_jobPath) + "': " + WideToUtf8(jobHashError));
		}
		manifest["jobHash"] = jobHash;
		manifest["jobHashAlgorithm"] = "sha256";
		const json job = json::parse(jobText);
		if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
			throw std::runtime_error("unsupported job kind in " + PathToUtf8(a_jobPath));
		}
		if (job.value("schemaVersion", 0) != 1) {
			throw std::runtime_error("unsupported bake job schemaVersion in " + PathToUtf8(a_jobPath));
		}
		manifest["bakeSignature"] = BuildBakeSignature(job);
		manifest["bakeSignatureAlgorithm"] = "sha256";
		manifest["bakeSignatureVersion"] = 1;
		const json& equipment = job.at("equipment");
		const json& textures = equipment.at("textures");
		if (!textures.is_array() || textures.empty()) {
			throw std::runtime_error("job contains no BaseColor textures: " + PathToUtf8(a_jobPath));
		}
		std::vector<std::wstring> baseVirtualTextures;
		for (const auto& value : textures) {
			if (value.is_string()) {
				baseVirtualTextures.push_back(Utf8ToWide(value.get<std::string>()));
			}
		}
		RemoveExcludedSkinTextures(baseVirtualTextures);
		if (baseVirtualTextures.empty()) {
			throw std::runtime_error("job contains only excluded body/hand skin textures: " + PathToUtf8(a_jobPath));
		}
		const std::vector<std::wstring> normalVirtualTextures = NormalTexturePathsForJob(equipment, a_resolver, baseVirtualTextures);
		{
			std::vector<std::wstring> missingSources;
			const auto checkLooseSources = [&](const std::vector<std::wstring>& a_paths) {
				for (const std::wstring& virtualPath : a_paths) {
					std::wstring normalized;
					try {
						normalized = NormalizeVirtualPath(virtualPath);
					} catch (const std::exception&) {
						missingSources.push_back(virtualPath);
						continue;
					}
					if (!a_resolver.Resolve(normalized)) {
						missingSources.push_back(normalized);
					}
				}
			};
			checkLooseSources(baseVirtualTextures);
			checkLooseSources(normalVirtualTextures);
			if (!missingSources.empty()) {
				std::string message = "preflight failed: source texture is missing as a loose file (BSA/BA2 archives are not read): ";
				for (size_t i = 0; i < missingSources.size(); ++i) {
					if (i != 0) {
						message += ", ";
					}
					message += WideToUtf8(missingSources[i]);
				}
				throw std::runtime_error(message);
			}
		}
		if (normalVirtualTextures.empty()) {
			std::cout << "  [warn] no Normal source paths resolved for this equipment; BaseColor will be baked without a Normal map\n";
		}
		const std::wstring equipmentName = Utf8ToWide(equipment.value("name", std::string()));
		const std::wstring presetId = Utf8ToWide(equipment.value("presetId", std::string()));
		manifest["equipment"] = {
			{ "name", equipment.value("name", std::string()) },
			{ "targetActorFormID", equipment.value("targetActorFormID", 0u) },
			{ "targetActorName", equipment.value("targetActorName", std::string()) },
			{ "presetId", equipment.value("presetId", std::string()) }
		};
		manifest["preset"] = job.value("preset", json::object());
		manifest["options"] = {
			{ "previewSize", a_options.previewSize },
			{ "gpuRequested", a_options.useGpu },
			{ "gpuDevice", a_gpu.device != nullptr }
		};

		BakeParams params = ParseBakeParams(job);

		std::optional<KnitData> knitData;
		if (params.knitStrength > 0.0f && !params.knitCustomPath.empty()) {
			const std::optional<fs::path> knitPath = a_resolver.Resolve(params.knitCustomPath);
			if (knitPath) {
				knitData = BuildKnitData(*knitPath, params.knitTargetStd, params.knitFlipY);
				if (!knitData) {
					throw std::runtime_error("preflight failed: cannot read custom weave normal '" + WideToUtf8(params.knitCustomPath) + "' (" +
											 PathToUtf8(*knitPath) + ")");
				}
			} else {
				throw std::runtime_error("preflight failed: custom weave normal was not found as a loose file: " + WideToUtf8(params.knitCustomPath));
			}
		}

		const std::wstring jobStem = a_jobPath.stem().wstring();
		const fs::path jobOutDir = a_outDir / jobStem;
		const fs::path ddsDir = jobOutDir / L"dds";
		const fs::path previewDir = jobOutDir / L"preview";
		const fs::path manifestPath = jobOutDir / L"manifest.json";
		std::error_code ec;
		fs::create_directories(previewDir, ec);
		if (ec) {
			throw std::runtime_error("cannot create bake output directory: " + PathToUtf8(jobOutDir));
		}

		manifest["status"] = "ok";
		json textureResults = json::array();
		json skippedResults = json::array();
		std::set<std::wstring> previewNames;

		std::cout << "[" << WideToUtf8(equipmentName) << "] preset " << WideToUtf8(presetId) << " -> " << PathToUtf8(jobOutDir) << "\n";
		for (const auto& textureValue : textures) {
			if (!textureValue.is_string()) {
				skippedResults.push_back({ { "reason", "texture path is not a string" } });
				continue;
			}
			const std::wstring virtualPath = Utf8ToWide(textureValue.get<std::string>());
			if (!MatchesFilters(a_options, virtualPath)) {
				skippedResults.push_back({ { "sourceVirtual", WideToUtf8(virtualPath) }, { "reason", "filtered out" } });
				continue;
			}

			const std::wstring stem = CandidatePreviewStem(virtualPath);
			std::wstring previewStem = stem;
			for (int suffix = 2; previewNames.count(ToLower(previewStem)) != 0; ++suffix) {
				previewStem = stem + L"_" + std::to_wstring(suffix);
			}
			previewNames.insert(ToLower(previewStem));

			std::cout << "  " << WideToUtf8(virtualPath) << "\n";
			BakeResult outcome = BakeTexture(a_resolver, params, knitData ? &*knitData : nullptr, virtualPath, ddsDir, previewDir, previewStem,
				a_options.previewSize, a_gpu, a_options.useGpu);
			if (outcome.success) {
				textureResults.push_back(outcome.result);
				std::cout << "    ok -> " << outcome.result.value("preview", std::string()) << " | " << outcome.result.value("dds", std::string())
				          << " | " << outcome.result.value("format", std::string()) << " " << outcome.result.value("width", 0) << "x"
				          << outcome.result.value("height", 0) << " | " << outcome.result.value("mipLevels", 0) << " mip(s)\n";
			} else {
				manifest["status"] = "partial";
				textureResults.push_back(outcome.result);
				std::cout << "    FAILED: " << outcome.result.value("error", std::string()) << "\n";
			}
		}

		json normalTextureResults = json::array();
		json normalSkippedResults = json::array();
		if (!normalVirtualTextures.empty()) {
			std::cout << "  normal maps:\n";
		}
		for (const std::wstring& virtualPath : normalVirtualTextures) {
			if (!MatchesFilters(a_options, virtualPath)) {
				normalSkippedResults.push_back({ { "sourceVirtual", WideToUtf8(virtualPath) }, { "mapType", "normal" }, { "reason", "filtered out" } });
				continue;
			}

			const std::wstring stem = CandidatePreviewStem(virtualPath);
			std::wstring previewStem = stem;
			for (int suffix = 2; previewNames.count(ToLower(previewStem)) != 0; ++suffix) {
				previewStem = stem + L"_" + std::to_wstring(suffix);
			}
			previewNames.insert(ToLower(previewStem));

			std::cout << "  [normal] " << WideToUtf8(virtualPath) << "\n";
			BakeResult outcome = BakeNormalTexture(a_resolver, params, knitData ? &*knitData : nullptr, virtualPath, ddsDir, previewDir,
				previewStem, a_options.previewSize, a_gpu, a_options.useGpu);
			if (outcome.success) {
				normalTextureResults.push_back(outcome.result);
				std::cout << "    ok -> " << outcome.result.value("preview", std::string()) << " | " << outcome.result.value("dds", std::string())
				          << " | " << outcome.result.value("format", std::string()) << " " << outcome.result.value("width", 0) << "x"
				          << outcome.result.value("height", 0) << " | " << outcome.result.value("mipLevels", 0) << " mip(s)\n";
			} else {
				manifest["status"] = "partial";
				normalTextureResults.push_back(outcome.result);
				std::cout << "    FAILED: " << outcome.result.value("error", std::string()) << "\n";
			}
		}

		manifest["textures"] = std::move(textureResults);
		manifest["normalTextures"] = std::move(normalTextureResults);
		manifest["skipped"] = std::move(skippedResults);
		manifest["normalSkipped"] = std::move(normalSkippedResults);
		bool anyFailed = false;
		for (const char* listName : { "textures", "normalTextures" }) {
			for (const auto& entry : manifest[listName]) {
				if (entry.contains("error")) {
					anyFailed = true;
					break;
				}
			}
			if (anyFailed) {
				break;
			}
		}
		if (manifest["textures"].empty() && manifest["normalTextures"].empty() && !anyFailed) {
			manifest["status"] = "empty";
		}
		EnsureParentDirectory(manifestPath);
		std::ofstream manifestOut(manifestPath, std::ios::binary | std::ios::trunc);
		if (!manifestOut) {
			throw std::runtime_error("cannot write manifest: " + PathToUtf8(manifestPath));
		}
		const std::string manifestText = manifest.dump(2);
		manifestOut.write(manifestText.data(), static_cast<std::streamsize>(manifestText.size()));
		manifestOut.close();
		return manifest;
	}

	// ---------------------------------------------------------------------------------------------------------
	// Replacement markers (human-readable txt) + safety helpers
	// ---------------------------------------------------------------------------------------------------------

	struct SwapMarkerEntry
	{
		std::wstring mode;
		std::wstring textureRelative;
		std::wstring target;
		std::wstring originalSource;
		std::wstring referenceCopy;
		std::wstring bakedDDS;
		std::wstring originalSha256;
		std::wstring targetSha256;
		std::wstring provider;
		std::wstring replacedAt;
	};

	constexpr wchar_t kSwapMarkerFileName[] = L"swap_markers.txt";

	std::wstring LocalTimestamp()
	{
		SYSTEMTIME now{};
		GetLocalTime(&now);
		wchar_t buffer[64]{};
		swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u:%02u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
		return buffer;
	}

	std::string AsciiLower(std::string a_text)
	{
		for (char& ch : a_text) {
			if (ch >= 'A' && ch <= 'Z') {
				ch = static_cast<char>(ch - 'A' + 'a');
			}
		}
		return a_text;
	}

	bool LoadSwapMarkers(const fs::path& a_markerPath, std::vector<SwapMarkerEntry>& a_entries, std::wstring& a_error)
	{
		a_entries.clear();
		a_error.clear();
		std::error_code ec;
		if (!fs::is_regular_file(a_markerPath, ec)) {
			return true;
		}
		std::string text;
		try {
			text = ReadTextFile(a_markerPath);
		} catch (const std::exception& e) {
			a_error = Utf8ToWide(e.what());
			return false;
		}

		std::map<std::string, std::string> current;
		auto flush = [&]() {
			if (current.empty()) {
				return;
			}
			auto value = [&](const char* a_key) -> std::wstring {
				const auto found = current.find(a_key);
				return found == current.end() ? std::wstring() : Utf8ToWide(found->second);
			};
			SwapMarkerEntry entry;
			entry.mode = value("mode");
			entry.textureRelative = value("texture");
			entry.target = value("target");
			entry.originalSource = value("originalsource");
			entry.referenceCopy = value("referencecopy");
			entry.bakedDDS = value("bakeddds");
			entry.originalSha256 = value("originalsha256");
			entry.targetSha256 = value("targetsha256");
			entry.provider = value("provider");
			entry.replacedAt = value("replacedat");
			if (!entry.textureRelative.empty()) {
				a_entries.push_back(std::move(entry));
			}
			current.clear();
		};

		std::istringstream stream(text);
		std::string line;
		while (std::getline(stream, line)) {
			line = TrimAsciiNarrow(line);
			if (line.empty() || line[0] == '#') {
				continue;
			}
			if (line[0] == '[') {
				flush();
				continue;
			}
			const size_t separator = line.find('=');
			if (separator == std::string::npos) {
				continue;
			}
			current[AsciiLower(TrimAsciiNarrow(line.substr(0, separator)))] = TrimAsciiNarrow(line.substr(separator + 1));
		}
		flush();
		return true;
	}

	bool WriteSwapMarkers(const fs::path& a_markerPath, const std::vector<SwapMarkerEntry>& a_entries, std::wstring& a_error)
	{
		a_error.clear();
		try {
			EnsureParentDirectory(a_markerPath);
		} catch (const std::exception& e) {
			a_error = Utf8ToWide(e.what());
			return false;
		}
		std::string text = "\xEF\xBB\xBF";
		text += "# StockingBake swap markers v1\r\n";
		for (const SwapMarkerEntry& entry : a_entries) {
			text += "\r\n[entry]\r\n";
			text += "mode=" + WideToUtf8(entry.mode.empty() ? L"overwrite" : entry.mode) + "\r\n";
			text += "texture=" + WideToUtf8(entry.textureRelative) + "\r\n";
			text += "target=" + WideToUtf8(entry.target) + "\r\n";
			text += "originalSource=" + WideToUtf8(entry.originalSource) + "\r\n";
			text += "referenceCopy=" + WideToUtf8(entry.referenceCopy) + "\r\n";
			text += "bakedDDS=" + WideToUtf8(entry.bakedDDS) + "\r\n";
			text += "originalSha256=" + WideToUtf8(entry.originalSha256) + "\r\n";
			text += "targetSha256=" + WideToUtf8(entry.targetSha256) + "\r\n";
			text += "provider=" + WideToUtf8(entry.provider) + "\r\n";
			text += "replacedAt=" + WideToUtf8(entry.replacedAt) + "\r\n";
		}
		const fs::path temp = a_markerPath.wstring() + L".tmp";
		{
			std::ofstream out(temp, std::ios::binary | std::ios::trunc);
			if (!out) {
				a_error = L"无法写入标记文件: " + temp.wstring();
				return false;
			}
			out.write(text.data(), static_cast<std::streamsize>(text.size()));
			if (!out) {
				a_error = L"无法写入标记文件: " + temp.wstring();
				DeleteFileW(temp.c_str());
				return false;
			}
		}
		if (!MoveFileExW(temp.c_str(), a_markerPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
			a_error = L"无法更新标记文件: " + a_markerPath.wstring() + L" (Win32 " + std::to_wstring(GetLastError()) + L")";
			DeleteFileW(temp.c_str());
			return false;
		}
		return true;
	}

	const SwapMarkerEntry* FindSwapMarker(const std::vector<SwapMarkerEntry>& a_entries, std::wstring_view a_textureRelative)
	{
		const std::wstring wanted = ToLower(std::wstring(a_textureRelative));
		for (const SwapMarkerEntry& entry : a_entries) {
			if (ToLower(entry.textureRelative) == wanted) {
				return &entry;
			}
		}
		return nullptr;
	}

	enum class SwapState
	{
		Unreplaced,
		Replaced,
		Conflict
	};

	const char* SwapStateName(SwapState a_state)
	{
		switch (a_state) {
		case SwapState::Replaced:
			return "replaced";
		case SwapState::Conflict:
			return "conflict";
		default:
			return "unreplaced";
		}
	}

	bool SamePath(const fs::path& a_left, const fs::path& a_right)
	{
		std::error_code ec;
		if (fs::exists(a_left, ec) && fs::exists(a_right, ec) && fs::equivalent(a_left, a_right, ec) && !ec) {
			return true;
		}
		return ToLower(a_left.lexically_normal().wstring()) == ToLower(a_right.lexically_normal().wstring());
	}

	SwapState EvaluateSwapState(
		const std::vector<SwapMarkerEntry>& a_markers,
		std::wstring_view a_textureRelative,
		const fs::path& a_currentWinner)
	{
		const SwapMarkerEntry* marker = FindSwapMarker(a_markers, a_textureRelative);
		if (!marker) {
			return SwapState::Unreplaced;
		}
		const fs::path targetPath(marker->target);
		std::error_code ec;
		if (marker->target.empty() || marker->targetSha256.empty() || !fs::is_regular_file(targetPath, ec)) {
			return SwapState::Conflict;
		}
		if (a_currentWinner.empty() || !SamePath(targetPath, a_currentWinner)) {
			return SwapState::Conflict;
		}
		std::string currentHash;
		std::wstring hashError;
		if (!Sha256File(targetPath, currentHash, hashError)) {
			return SwapState::Conflict;
		}
		return ToLower(Utf8ToWide(currentHash)) == ToLower(marker->targetSha256) ? SwapState::Replaced : SwapState::Conflict;
	}

	struct JobBakeState
	{
		bool ready = false;
		std::string currentBakeSignature;
		std::string manifestBakeSignature;
		std::wstring reason;
	};

	JobBakeState EvaluateJobBakeState(const fs::path& a_jobPath, const fs::path& a_outDir)
	{
		JobBakeState state;
		try {
			const json job = json::parse(ReadTextFile(a_jobPath));
			if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
				state.reason = L"当前任务不是 StockingMaterialBakeJob";
				return state;
			}
			if (job.value("schemaVersion", 0) != 1) {
				state.reason = L"当前任务 schemaVersion 不支持";
				return state;
			}
			state.currentBakeSignature = BuildBakeSignature(job);
		} catch (const std::exception& e) {
			state.reason = L"无法读取当前任务文件: " + Utf8ToWide(e.what());
			return state;
		}
		const fs::path manifestPath = a_outDir / a_jobPath.stem() / L"manifest.json";
		std::error_code ec;
		if (!fs::is_regular_file(manifestPath, ec)) {
			state.reason = L"尚未烘焙（manifest 不存在）";
			return state;
		}
		try {
			const json manifest = json::parse(ReadTextFile(manifestPath));
			if (manifest.value("kind", std::string()) != "StockingMaterialBakeResult") {
				state.reason = L"manifest 类型不匹配";
				return state;
			}
			state.manifestBakeSignature = manifest.value("bakeSignature", std::string());
			if (state.manifestBakeSignature.empty()) {
				state.reason = L"manifest 没有 bakeSignature（需用本版本重新烘焙）";
				return state;
			}
			if (AsciiLower(state.manifestBakeSignature) != AsciiLower(state.currentBakeSignature)) {
				state.reason = L"烘焙参数已改变，烘焙结果已过期";
				return state;
			}
			if (manifest.value("status", std::string()) != "ok") {
				state.reason = L"上次烘焙未完整成功（需重新烘焙）";
				return state;
			}
			state.ready = true;
		} catch (const std::exception& e) {
			state.reason = L"manifest 读取失败: " + Utf8ToWide(e.what());
		}
		return state;
	}

	struct JobMarkerSet
	{
		fs::path jobDir;
		std::vector<SwapMarkerEntry> entries;
	};

	struct GlobalMarkerIndex
	{
		std::vector<JobMarkerSet> jobs;
		std::vector<std::wstring> errors;
	};

	GlobalMarkerIndex LoadGlobalMarkerIndex(const fs::path& a_outDir)
	{
		GlobalMarkerIndex index;
		std::error_code ec;
		if (!fs::is_directory(a_outDir, ec)) {
			return index;
		}
		for (const auto& entry : fs::directory_iterator(a_outDir, ec)) {
			if (ec) {
				break;
			}
			std::error_code fileEc;
			if (!entry.is_directory(fileEc)) {
				continue;
			}
			const fs::path markerPath = entry.path() / kSwapMarkerFileName;
			if (!fs::is_regular_file(markerPath, fileEc)) {
				continue;
			}
			JobMarkerSet set;
			set.jobDir = entry.path();
			std::wstring markerError;
			if (!LoadSwapMarkers(markerPath, set.entries, markerError)) {
				index.errors.push_back(entry.path().filename().wstring() + L": " + markerError);
				continue;
			}
			if (!set.entries.empty()) {
				index.jobs.push_back(std::move(set));
			}
		}
		return index;
	}

	bool FindOtherJobMarkerOwner(
		const GlobalMarkerIndex& a_index,
		const fs::path& a_currentJobDir,
		const fs::path& a_target,
		std::wstring& a_ownerJob,
		std::wstring& a_ownerTexture)
	{
		for (const JobMarkerSet& set : a_index.jobs) {
			if (SamePath(set.jobDir, a_currentJobDir)) {
				continue;
			}
			for (const SwapMarkerEntry& entry : set.entries) {
				if (entry.target.empty()) {
					continue;
				}
				if (SamePath(entry.target, a_target)) {
					a_ownerJob = set.jobDir.filename().wstring();
					a_ownerTexture = entry.textureRelative;
					return true;
				}
			}
		}
		return false;
	}

	bool WritePathReport(const Options& a_options, const std::vector<fs::path>& a_jobs, const TextureResolver& a_resolver, const fs::path& a_outDir)
	{
		json report;
		report["schemaVersion"] = 1;
		report["kind"] = "StockingMaterialPathReport";
		report["tool"] = { { "name", WideToUtf8(kToolName) }, { "version", WideToUtf8(kToolVersion) } };
		report["jobs"] = json::array();
		const GlobalMarkerIndex globalMarkers = LoadGlobalMarkerIndex(a_outDir);
		const bool markerIndexOk = globalMarkers.errors.empty();
		json markerIndexErrors = json::array();
		for (const std::wstring& markerIndexError : globalMarkers.errors) {
			markerIndexErrors.push_back(WideToUtf8(markerIndexError));
		}
		report["markerIndexErrors"] = std::move(markerIndexErrors);
		size_t textureCount = 0;
		size_t resolvedCount = 0;
		size_t replacedCount = 0;
		size_t conflictCount = 0;

		for (const auto& jobPath : a_jobs) {
			json jobReport;
			jobReport["jobFile"] = PathToUtf8(jobPath);
			jobReport["textures"] = json::array();
			try {
				const json job = json::parse(ReadTextFile(jobPath));
				if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
					throw std::runtime_error("unsupported job kind");
				}
				if (job.value("schemaVersion", 0) != 1) {
					throw std::runtime_error("unsupported bake job schemaVersion");
				}
				const json& equipment = job.at("equipment");
				jobReport["equipment"] = {
					{ "name", equipment.value("name", std::string()) },
					{ "targetActorFormID", equipment.value("targetActorFormID", 0u) },
					{ "targetActorName", equipment.value("targetActorName", std::string()) },
					{ "targetRoot", equipment.value("targetRoot", std::string()) },
					{ "presetId", equipment.value("presetId", std::string()) }
				};
				jobReport["preset"] = job.value("preset", json::object());
				const fs::path jobOutDir = a_outDir / jobPath.stem();
				const fs::path markerPath = jobOutDir / kSwapMarkerFileName;
				const JobBakeState bakeState = EvaluateJobBakeState(jobPath, a_outDir);
				jobReport["bakeFresh"] = bakeState.ready;
				jobReport["bakeFreshReason"] = WideToUtf8(bakeState.reason);
				std::vector<SwapMarkerEntry> markers;
				std::wstring markerError;
				const bool markersLoaded = LoadSwapMarkers(markerPath, markers, markerError);
				if (!markerError.empty()) {
					jobReport["markerError"] = WideToUtf8(markerError);
				}
				const json& textures = equipment.at("textures");
				std::vector<std::wstring> baseVirtualTextures;
				if (textures.is_array()) {
					for (const auto& value : textures) {
						if (value.is_string()) {
							baseVirtualTextures.push_back(Utf8ToWide(value.get<std::string>()));
						}
					}
				}
				RemoveExcludedSkinTextures(baseVirtualTextures);
				const std::vector<std::wstring> normalVirtualTextures = NormalTexturePathsForJob(equipment, a_resolver, baseVirtualTextures);
				jobReport["normalTextures"] = json::array();

				const auto appendTextureReport = [&](const json& textureValue, const char* mapType, json& destination) {
					if (!textureValue.is_string()) {
						return;
					}
					json textureReport;
					const std::wstring virtualPath = Utf8ToWide(textureValue.get<std::string>());
					textureReport["virtualPath"] = textureValue.get<std::string>();
					textureReport["mapType"] = mapType;
					textureReport["bakeFresh"] = bakeState.ready;
					textureReport["bakeFreshReason"] = WideToUtf8(bakeState.reason);
					try {
						const std::wstring normalized = NormalizeVirtualPath(virtualPath);
						textureReport["dataRelative"] = WideToUtf8(normalized);
						textureReport["dataPath"] = WideToUtf8(L"Data\\" + normalized);
						const fs::path relative(normalized);
						textureReport["dataDirectory"] = WideToUtf8((fs::path(L"Data") / relative).parent_path().wstring());
						const std::optional<TextureResolver::ResolvedFile> resolved = a_resolver.ResolveDetailed(normalized);
						const fs::path currentWinner = resolved ? resolved->path : fs::path();
						if (resolved) {
							textureReport["resolved"] = true;
							textureReport["resolvedPath"] = PathToUtf8(resolved->path);
							textureReport["resolvedDirectory"] = PathToUtf8(resolved->path.parent_path());
							textureReport["provider"] = WideToUtf8(resolved->provider);
							++resolvedCount;
						} else {
							textureReport["resolved"] = false;
							textureReport["provider"] = "";
						}
						const fs::path ddsPath = jobOutDir / L"dds" / relative;
						const fs::path previewPath = jobOutDir / L"preview" / (relative.stem().wstring() + L".png");
						textureReport["bakedDDS"] = PathToUtf8(ddsPath);
						textureReport["bakedPreview"] = PathToUtf8(previewPath);
						std::error_code ec;
						textureReport["bakedExists"] = fs::is_regular_file(ddsPath, ec);
						textureReport["previewExists"] = fs::is_regular_file(previewPath, ec);
						textureReport["markerFile"] = PathToUtf8(markerPath);
						const SwapMarkerEntry* marker = FindSwapMarker(markers, normalized);
						const fs::path targetPath = marker ? fs::path(marker->target) : currentWinner;
						if (!targetPath.empty()) {
							textureReport["replaceTarget"] = PathToUtf8(targetPath);
						}
						if (!markerIndexOk) {
							textureReport["sharedMarkerJob"] = "（marker 文件无法读取）";
						} else if (!targetPath.empty()) {
							std::wstring ownerJob;
							std::wstring ownerTexture;
							if (FindOtherJobMarkerOwner(globalMarkers, jobOutDir, targetPath, ownerJob, ownerTexture)) {
								textureReport["sharedMarkerJob"] = WideToUtf8(ownerJob);
								textureReport["sharedMarkerTexture"] = WideToUtf8(ownerTexture);
							}
						}
						textureReport["writeMode"] = marker ? WideToUtf8(marker->mode.empty() ? L"overwrite" : marker->mode) : "live";
						SwapState state = SwapState::Unreplaced;
						if (!markersLoaded) {
							state = SwapState::Conflict;
						} else if (marker) {
							state = EvaluateSwapState(markers, normalized, currentWinner);
						}
						textureReport["swapState"] = SwapStateName(state);
						if (state == SwapState::Replaced) {
							++replacedCount;
						} else if (state == SwapState::Conflict) {
							++conflictCount;
						}
						if (marker) {
							textureReport["originalSourcePath"] = WideToUtf8(marker->originalSource);
							textureReport["referenceCopy"] = WideToUtf8(marker->referenceCopy);
							textureReport["replacedAt"] = WideToUtf8(marker->replacedAt);
						}
					} catch (const std::exception& e) {
						textureReport["resolved"] = false;
						textureReport["error"] = e.what();
					}
					destination.push_back(std::move(textureReport));
					++textureCount;
				};

				if (textures.is_array()) {
					for (const auto& textureValue : textures) {
						appendTextureReport(textureValue, "baseColor", jobReport["textures"]);
					}
				}
				for (const std::wstring& normalPath : normalVirtualTextures) {
					appendTextureReport(json(WideToUtf8(normalPath)), "normal", jobReport["normalTextures"]);
				}
			} catch (const std::exception& e) {
				jobReport["error"] = e.what();
			}
			report["jobs"].push_back(std::move(jobReport));
		}

		report["textureCount"] = textureCount;
		report["resolvedCount"] = resolvedCount;
		report["replacedCount"] = replacedCount;
		report["conflictCount"] = conflictCount;

		EnsureParentDirectory(a_options.describePath);
		std::ofstream out(a_options.describePath, std::ios::binary | std::ios::trunc);
		if (!out) {
			std::cerr << "ERROR: path report write failed: " << PathToUtf8(a_options.describePath) << "\n";
			return false;
		}
		const std::string text = report.dump(2);
		out.write(text.data(), static_cast<std::streamsize>(text.size()));
		return out.good();
	}

	std::vector<std::wstring> LoadJobTexturePaths(const fs::path& a_jobPath, const TextureResolver& a_resolver)
	{
		const json job = json::parse(ReadTextFile(a_jobPath));
		if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
			throw std::runtime_error("unsupported job kind");
		}
		if (job.value("schemaVersion", 0) != 1) {
			throw std::runtime_error("unsupported bake job schemaVersion");
		}
		const json& equipment = job.at("equipment");
		std::vector<std::wstring> textures;
		const json& values = equipment.at("textures");
		if (values.is_array()) {
			for (const json& value : values) {
				if (value.is_string()) {
					textures.push_back(Utf8ToWide(value.get<std::string>()));
				}
			}
		}
		RemoveExcludedSkinTextures(textures);
		if (textures.empty()) {
			throw std::runtime_error("job contains only excluded body/hand skin textures");
		}
		const std::vector<std::wstring> normals = NormalTexturePathsForJob(equipment, a_resolver, textures);
		std::set<std::wstring> seen;
		for (const std::wstring& texture : textures) {
			seen.insert(ToLower(texture));
		}
		for (const std::wstring& normal : normals) {
			if (IsExcludedSkinTexture(normal)) {
				continue;
			}
			const std::wstring key = ToLower(normal);
			if (seen.insert(key).second) {
				textures.push_back(normal);
			}
		}
		return textures;
	}

	bool CopyReferenceFile(const fs::path& a_source, const fs::path& a_destination, std::wstring& a_error)
	{
		a_error.clear();
		try {
			EnsureParentDirectory(a_destination);
			std::error_code ec;
			fs::copy_file(a_source, a_destination, fs::copy_options::overwrite_existing, ec);
			if (ec) {
				a_error = L"复制参考原图失败: " + a_destination.wstring() + L" (" + Utf8ToWide(ec.message()) + L")";
				return false;
			}
			return true;
		} catch (const std::exception& e) {
			a_error = Utf8ToWide(e.what());
			return false;
		}
	}

	bool WriteFileInPlace(const fs::path& a_source, const fs::path& a_target, std::wstring& a_error)
	{
		a_error.clear();
		HANDLE source = CreateFileW(a_source.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (source == INVALID_HANDLE_VALUE) {
			a_error = L"无法打开写入源: " + a_source.wstring() + L" (Win32 " + std::to_wstring(GetLastError()) + L")";
			return false;
		}
		HANDLE target = CreateFileW(a_target.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (target == INVALID_HANDLE_VALUE) {
			const DWORD errorCode = GetLastError();
			CloseHandle(source);
			a_error = L"无法打开目标原文件: " + a_target.wstring() + L" (Win32 " + std::to_wstring(errorCode) + L")";
			return false;
		}
		std::vector<char> buffer(1024 * 1024);
		bool ok = true;
		DWORD lastError = 0;
		for (;;) {
			DWORD read = 0;
			if (!ReadFile(source, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
				ok = false;
				lastError = GetLastError();
				break;
			}
			if (read == 0) {
				break;
			}
			DWORD offset = 0;
			while (offset < read) {
				DWORD written = 0;
				if (!WriteFile(target, buffer.data() + offset, read - offset, &written, nullptr) || written == 0) {
					ok = false;
					lastError = GetLastError();
					break;
				}
				offset += written;
			}
			if (!ok) {
				break;
			}
		}
		if (ok && !SetEndOfFile(target)) {
			ok = false;
			lastError = GetLastError();
		}
		if (ok) {
			FlushFileBuffers(target);
		}
		CloseHandle(target);
		CloseHandle(source);
		if (!ok) {
			a_error = L"原地写入失败: " + a_target.wstring() + L" (Win32 " + std::to_wstring(lastError) + L")";
			return false;
		}
		return true;
	}

	int RunSwapMode(const std::vector<fs::path>& a_jobs, const TextureResolver& a_resolver, const fs::path& a_outDir)
	{
		size_t applied = 0;
		size_t updated = 0;
		size_t conflicts = 0;
		size_t failures = 0;
		size_t blocked = 0;
		const GlobalMarkerIndex globalMarkers = LoadGlobalMarkerIndex(a_outDir);
		if (!globalMarkers.errors.empty()) {
			for (const std::wstring& markerIndexError : globalMarkers.errors) {
				std::cerr << "SWAP blocked (marker file read failed): " << WideToUtf8(markerIndexError) << "\n";
			}
			std::cerr << "SWAP blocked: cannot verify shared-source ownership until marker files are readable\n";
			return 1;
		}
		for (const auto& jobPath : a_jobs) {
			const fs::path jobOutDir = a_outDir / jobPath.stem();
			const fs::path markerPath = jobOutDir / kSwapMarkerFileName;
			std::vector<SwapMarkerEntry> markers;
			std::wstring markerError;
			if (!LoadSwapMarkers(markerPath, markers, markerError)) {
				std::cerr << "SWAP marker read failed for " << PathToUtf8(markerPath) << ": " << WideToUtf8(markerError) << "\n";
				++failures;
				continue;
			}
			std::vector<std::wstring> textures;
			try {
				textures = LoadJobTexturePaths(jobPath, a_resolver);
			} catch (const std::exception& e) {
				std::cerr << "SWAP job read failed for " << PathToUtf8(jobPath) << ": " << e.what() << "\n";
				++failures;
				continue;
			}
			const JobBakeState bakeState = EvaluateJobBakeState(jobPath, a_outDir);
			if (!bakeState.ready) {
				std::cout << "SWAP blocked (bake result is not current): " << WideToUtf8(bakeState.reason) << "\n";
				++blocked;
				continue;
			}
			{
				std::vector<std::wstring> preflightIssues;
				for (const std::wstring& virtualPath : textures) {
					std::wstring normalized;
					try {
						normalized = NormalizeVirtualPath(virtualPath);
					} catch (const std::exception& e) {
						preflightIssues.push_back(L"invalid texture path " + virtualPath + L": " + Utf8ToWide(e.what()));
						continue;
					}
					const std::optional<TextureResolver::ResolvedFile> resolved = a_resolver.ResolveDetailed(normalized);
					if (!resolved) {
						preflightIssues.push_back(L"source texture not found as a loose file (BSA/BA2 archives are not read): " + normalized);
						continue;
					}
					const fs::path baked = jobOutDir / L"dds" / fs::path(normalized);
					if (!fs::is_regular_file(baked)) {
						preflightIssues.push_back(L"baked DDS missing: " + baked.wstring());
					}
					std::wstring ownerJob;
					std::wstring ownerTexture;
					if (FindOtherJobMarkerOwner(globalMarkers, jobOutDir, resolved->path, ownerJob, ownerTexture)) {
						preflightIssues.push_back(L"source texture is already managed by another replaced equipment '" + ownerJob + L"' (" + ownerTexture + L")");
					}
					if (const SwapMarkerEntry* marker = FindSwapMarker(markers, normalized)) {
						if (marker->mode != L"live") {
							preflightIssues.push_back(L"legacy overwrite marker exists; restore this equipment first: " + normalized);
						} else if (marker->target.empty() || !SamePath(marker->target, resolved->path)) {
							preflightIssues.push_back(L"current winning source changed since replacement: " + normalized);
						} else {
							std::string targetHash;
							std::wstring hashError;
							if (marker->targetSha256.empty() || !Sha256File(resolved->path, targetHash, hashError) ||
								ToLower(Utf8ToWide(targetHash)) != ToLower(marker->targetSha256)) {
								preflightIssues.push_back(L"target content changed since last replacement: " + normalized);
							}
							const fs::path reference(marker->referenceCopy);
							std::string referenceHash;
							if (reference.empty() || marker->originalSha256.empty() || !fs::is_regular_file(reference) ||
								!Sha256File(reference, referenceHash, hashError) ||
								ToLower(Utf8ToWide(referenceHash)) != ToLower(marker->originalSha256)) {
								preflightIssues.push_back(L"original reference backup is missing or changed: " + normalized);
							}
						}
					}
				}
				if (!preflightIssues.empty()) {
					for (const std::wstring& issue : preflightIssues) {
						std::cout << "SWAP blocked (preflight): " << WideToUtf8(issue) << "\n";
					}
					++blocked;
					continue;
				}
			}
			for (const std::wstring& virtualPath : textures) {
				std::wstring normalized;
				try {
					normalized = NormalizeVirtualPath(virtualPath);
				} catch (const std::exception& e) {
					std::cerr << "SWAP FAILED invalid texture path " << WideToUtf8(virtualPath) << ": " << e.what() << "\n";
					++failures;
					continue;
				}
				const fs::path relative(normalized);
				const fs::path baked = jobOutDir / L"dds" / relative;
				const fs::path backup = jobOutDir / L"original" / relative;
				const std::optional<TextureResolver::ResolvedFile> resolved = a_resolver.ResolveDetailed(normalized);
				if (!resolved) {
					std::cout << "SWAP FAILED (current source texture not found): " << WideToUtf8(normalized) << "\n";
					++failures;
					continue;
				}
				const fs::path target = resolved->path;
				if (!fs::is_regular_file(baked)) {
					std::cout << "SWAP FAILED (baked DDS missing): " << PathToUtf8(baked) << "\n";
					++failures;
					continue;
				}
				if (!fs::is_regular_file(target)) {
					std::cout << "SWAP FAILED (current source is not a regular file): " << PathToUtf8(target) << "\n";
					++failures;
					continue;
				}
				if (const SwapMarkerEntry* marker = FindSwapMarker(markers, normalized)) {
					if (marker->mode != L"live") {
						std::cout << "SWAP conflict (legacy overwrite marker; run restore first): " << WideToUtf8(normalized) << "\n";
						++conflicts;
						continue;
					}
					if (!SamePath(marker->target, target)) {
						std::cout << "SWAP conflict (current winning source changed since replacement): " << PathToUtf8(target) << "\n";
						++conflicts;
						continue;
					}
					std::string currentHash;
					std::wstring hashError;
					if (marker->targetSha256.empty() || !Sha256File(target, currentHash, hashError) ||
						ToLower(Utf8ToWide(currentHash)) != ToLower(marker->targetSha256)) {
						std::cout << "SWAP conflict (target content changed since last replacement): " << PathToUtf8(target) << "\n";
						++conflicts;
						continue;
					}
					const fs::path reference(marker->referenceCopy);
					if (reference.empty() || marker->originalSha256.empty() || !fs::is_regular_file(reference)) {
						std::cout << "SWAP conflict (original reference backup missing): " << WideToUtf8(normalized) << "\n";
						++conflicts;
						continue;
					}
					std::string referenceHash;
					if (!Sha256File(reference, referenceHash, hashError) || ToLower(Utf8ToWide(referenceHash)) != ToLower(marker->originalSha256)) {
						std::cout << "SWAP conflict (original reference backup changed): " << PathToUtf8(reference) << "\n";
						++conflicts;
						continue;
					}
					const fs::path rollback = jobOutDir / L"swap_rollback.tmp";
					{
						std::error_code ec;
						fs::remove(rollback, ec);
						ec.clear();
						fs::copy_file(target, rollback, fs::copy_options::overwrite_existing, ec);
						if (ec) {
							std::cout << "SWAP FAILED (save rollback copy): " << ec.message() << "\n";
							++failures;
							continue;
						}
					}
					if (!WriteFileInPlace(baked, target, hashError)) {
						std::cout << "SWAP FAILED (live update): " << WideToUtf8(hashError) << "\n";
						std::wstring rollbackError;
						if (!WriteFileInPlace(rollback, target, rollbackError)) {
							std::cerr << "SWAP rollback FAILED: " << WideToUtf8(rollbackError) << "\n";
						}
						std::error_code removeEc;
						fs::remove(rollback, removeEc);
						++failures;
						continue;
					}
					std::string targetHash;
					if (!Sha256File(target, targetHash, hashError)) {
						std::cout << "SWAP FAILED (hash updated target): " << WideToUtf8(hashError) << "\n";
						std::wstring rollbackError;
						WriteFileInPlace(rollback, target, rollbackError);
						std::error_code removeEc;
						fs::remove(rollback, removeEc);
						++failures;
						continue;
					}
					SwapMarkerEntry entry = *marker;
					entry.mode = L"live";
					entry.targetSha256 = Utf8ToWide(targetHash);
					entry.bakedDDS = baked.wstring();
					entry.provider = resolved->provider;
					entry.replacedAt = LocalTimestamp();
					std::vector<SwapMarkerEntry> candidate = markers;
					bool found = false;
					for (SwapMarkerEntry& candidateEntry : candidate) {
						if (ToLower(candidateEntry.textureRelative) == ToLower(normalized)) {
							candidateEntry = entry;
							found = true;
							break;
						}
					}
					if (!found) {
						candidate.push_back(entry);
					}
					if (!WriteSwapMarkers(markerPath, candidate, hashError)) {
						std::cout << "SWAP FAILED (marker update): " << WideToUtf8(hashError) << "\n";
						std::wstring rollbackError;
						if (!WriteFileInPlace(rollback, target, rollbackError)) {
							std::cerr << "SWAP rollback FAILED: " << WideToUtf8(rollbackError) << "\n";
						}
						std::error_code removeEc;
						fs::remove(rollback, removeEc);
						++failures;
						continue;
					}
					markers = std::move(candidate);
					std::error_code removeEc;
					fs::remove(rollback, removeEc);
					++updated;
					std::cout << "SWAP updated (live): " << WideToUtf8(normalized) << " -> " << PathToUtf8(target) << "\n";
					continue;
				}

				std::wstring hashError;
				if (!CopyReferenceFile(target, backup, hashError)) {
					std::cout << "SWAP FAILED (reference copy): " << WideToUtf8(hashError) << "\n";
					++failures;
					continue;
				}
				std::string originalHash;
				if (!Sha256File(backup, originalHash, hashError)) {
					std::cout << "SWAP FAILED (hash reference copy): " << WideToUtf8(hashError) << "\n";
					++failures;
					continue;
				}
				if (!WriteFileInPlace(baked, target, hashError)) {
					std::cout << "SWAP FAILED (live write): " << WideToUtf8(hashError) << "\n";
					std::wstring rollbackError;
					if (!WriteFileInPlace(backup, target, rollbackError)) {
						std::cerr << "SWAP rollback FAILED: " << WideToUtf8(rollbackError) << "\n";
					}
					++failures;
					continue;
				}
				std::string targetHash;
				if (!Sha256File(target, targetHash, hashError)) {
					std::cout << "SWAP FAILED (hash target): " << WideToUtf8(hashError) << "\n";
					std::wstring rollbackError;
					WriteFileInPlace(backup, target, rollbackError);
					++failures;
					continue;
				}
				SwapMarkerEntry entry;
				entry.mode = L"live";
				entry.textureRelative = normalized;
				entry.target = target.wstring();
				entry.originalSource = target.wstring();
				entry.referenceCopy = backup.wstring();
				entry.bakedDDS = baked.wstring();
				entry.originalSha256 = Utf8ToWide(originalHash);
				entry.targetSha256 = Utf8ToWide(targetHash);
				entry.provider = resolved->provider;
				entry.replacedAt = LocalTimestamp();
				std::vector<SwapMarkerEntry> candidate = markers;
				candidate.push_back(entry);
				if (!WriteSwapMarkers(markerPath, candidate, hashError)) {
					std::cout << "SWAP FAILED (marker write): " << WideToUtf8(hashError) << "\n";
					std::wstring rollbackError;
					if (!WriteFileInPlace(backup, target, rollbackError)) {
						std::cerr << "SWAP rollback FAILED: " << WideToUtf8(rollbackError) << "\n";
					}
					++failures;
					continue;
				}
				markers = std::move(candidate);
				++applied;
				std::cout << "SWAP applied (live): " << WideToUtf8(normalized) << " -> " << PathToUtf8(target) << "\n";
			}
		}
		std::cout << "SWAP DONE applied=" << applied << " updated=" << updated << " conflicts=" << conflicts << " failures=" << failures
		          << " blocked=" << blocked << "\n";
		return (conflicts == 0 && failures == 0 && blocked == 0) ? 0 : 1;
	}

	struct RestoreCounts
	{
		size_t restored = 0;
		size_t cleaned = 0;
		size_t conflicts = 0;
		size_t failures = 0;
	};

	bool RestoreMarkerFile(const fs::path& a_markerPath, RestoreCounts& a_counts)
	{
		std::vector<SwapMarkerEntry> markers;
		std::wstring markerError;
		if (!LoadSwapMarkers(a_markerPath, markers, markerError)) {
			std::cerr << "RESTORE marker read failed for " << PathToUtf8(a_markerPath) << ": " << WideToUtf8(markerError) << "\n";
			++a_counts.failures;
			return false;
		}
		size_t index = 0;
		while (index < markers.size()) {
			const SwapMarkerEntry entry = markers[index];
			const std::wstring mode = entry.mode.empty() ? L"overwrite" : entry.mode;
			bool removeEntry = false;
			try {
				const std::wstring normalized = NormalizeVirtualPath(entry.textureRelative);
				(void)normalized;
				std::error_code ec;
				if (mode == L"live") {
					if (entry.target.empty() || entry.targetSha256.empty() || entry.referenceCopy.empty() || entry.originalSha256.empty()) {
						std::cout << "RESTORE conflict (live marker is incomplete): " << WideToUtf8(entry.textureRelative) << "\n";
						++a_counts.conflicts;
						++index;
						continue;
					}
					const fs::path target(entry.target);
					const fs::path reference(entry.referenceCopy);
					if (!fs::is_regular_file(reference, ec)) {
						std::cout << "RESTORE conflict (reference backup missing): " << PathToUtf8(reference) << "\n";
						++a_counts.conflicts;
						++index;
						continue;
					}
					std::string referenceHash;
					std::wstring hashError;
					if (!Sha256File(reference, referenceHash, hashError) ||
						ToLower(Utf8ToWide(referenceHash)) != ToLower(entry.originalSha256)) {
						std::cout << "RESTORE conflict (reference backup hash changed): " << PathToUtf8(reference) << "\n";
						++a_counts.conflicts;
						++index;
						continue;
					}
					if (fs::is_regular_file(target, ec)) {
						std::string currentHash;
						if (!Sha256File(target, currentHash, hashError) ||
							ToLower(Utf8ToWide(currentHash)) != ToLower(entry.targetSha256)) {
							std::cout << "RESTORE conflict (live target hash changed): " << PathToUtf8(target) << "\n";
							++a_counts.conflicts;
							++index;
							continue;
						}
						std::wstring writeError;
						if (!WriteFileInPlace(reference, target, writeError)) {
							std::cout << "RESTORE FAILED (live restore): " << WideToUtf8(writeError) << "\n";
							++a_counts.failures;
							++index;
							continue;
						}
						std::string restoredHash;
						if (!Sha256File(target, restoredHash, hashError) ||
							ToLower(Utf8ToWide(restoredHash)) != ToLower(entry.originalSha256)) {
							std::cout << "RESTORE FAILED (restored target hash mismatch): " << PathToUtf8(target) << "\n";
							++a_counts.failures;
							++index;
							continue;
						}
						removeEntry = true;
						++a_counts.restored;
						std::cout << "RESTORE restored (live): " << PathToUtf8(target) << "\n";
					} else if (fs::is_directory(target.parent_path(), ec)) {
						fs::copy_file(reference, target, fs::copy_options::none, ec);
						if (ec) {
							std::cout << "RESTORE FAILED (recreate target): " << PathToUtf8(target) << " (" << ec.message() << ")\n";
							++a_counts.failures;
							++index;
							continue;
						}
						removeEntry = true;
						++a_counts.restored;
						std::cout << "RESTORE recreated (live): " << PathToUtf8(target) << "\n";
					} else {
						std::cout << "RESTORE conflict (target missing and parent directory absent): " << PathToUtf8(target) << "\n";
						++a_counts.conflicts;
						++index;
						continue;
					}
				} else if (mode == L"overwrite") {
					if (entry.target.empty()) {
						std::cout << "RESTORE conflict (legacy marker has no target): " << WideToUtf8(entry.textureRelative) << "\n";
						++a_counts.conflicts;
						++index;
						continue;
					}
					const fs::path target(entry.target);
					if (!fs::exists(target, ec)) {
						removeEntry = true;
						++a_counts.cleaned;
						std::cout << "RESTORE marker cleaned (legacy target already absent): " << PathToUtf8(target) << "\n";
					} else if (!fs::is_regular_file(target, ec)) {
						std::cout << "RESTORE conflict (legacy target is not a regular file): " << PathToUtf8(target) << "\n";
						++a_counts.conflicts;
						++index;
						continue;
					} else {
						std::string currentHash;
						std::wstring hashError;
						if (entry.targetSha256.empty() || !Sha256File(target, currentHash, hashError) ||
							ToLower(Utf8ToWide(currentHash)) != ToLower(entry.targetSha256)) {
							std::cout << "RESTORE conflict (legacy target hash changed): " << PathToUtf8(target) << "\n";
							++a_counts.conflicts;
							++index;
							continue;
						}
						fs::remove(target, ec);
						if (ec) {
							std::cout << "RESTORE FAILED (delete legacy target): " << PathToUtf8(target) << " (" << ec.message() << ")\n";
							++a_counts.failures;
							++index;
							continue;
						}
						removeEntry = true;
						++a_counts.restored;
						std::cout << "RESTORE removed (legacy overwrite): " << PathToUtf8(target) << "\n";
					}
				} else {
					std::cout << "RESTORE conflict (unknown marker mode): " << WideToUtf8(entry.textureRelative) << "\n";
					++a_counts.conflicts;
					++index;
					continue;
				}
			} catch (const std::exception& e) {
				std::cout << "RESTORE conflict (invalid marker entry): " << e.what() << "\n";
				++a_counts.conflicts;
				++index;
				continue;
			}
			if (removeEntry) {
				markers.erase(markers.begin() + static_cast<std::ptrdiff_t>(index));
				std::wstring writeError;
				if (!WriteSwapMarkers(a_markerPath, markers, writeError)) {
					std::cerr << "RESTORE marker write failed: " << WideToUtf8(writeError) << "\n";
					++a_counts.failures;
					return false;
				}
			} else {
				++index;
			}
		}
		return true;
	}

	int RunRestoreMode(const std::vector<fs::path>& a_jobs, const fs::path& a_outDir)
	{
		RestoreCounts counts;
		for (const auto& jobPath : a_jobs) {
			const fs::path markerPath = a_outDir / jobPath.stem() / kSwapMarkerFileName;
			std::error_code ec;
			if (!fs::is_regular_file(markerPath, ec)) {
				std::cout << "RESTORE no marker: " << PathToUtf8(markerPath) << "\n";
				continue;
			}
			RestoreMarkerFile(markerPath, counts);
		}
		std::cout << "RESTORE DONE removed=" << counts.restored << " cleaned=" << counts.cleaned << " conflicts=" << counts.conflicts << " failures=" << counts.failures << "\n";
		return (counts.conflicts == 0 && counts.failures == 0) ? 0 : 1;
	}

	int RunRestoreAllMode(const fs::path& a_outDir)
	{
		std::error_code ec;
		if (!fs::is_directory(a_outDir, ec)) {
			std::cout << "RESTORE nothing to do (output directory missing): " << PathToUtf8(a_outDir) << "\n";
			return 0;
		}
		std::vector<fs::path> markerFiles;
		for (const auto& entry : fs::directory_iterator(a_outDir, ec)) {
			if (ec) {
				break;
			}
			std::error_code fileEc;
			if (!entry.is_directory(fileEc)) {
				continue;
			}
			const fs::path markerPath = entry.path() / kSwapMarkerFileName;
			if (fs::is_regular_file(markerPath, fileEc)) {
				markerFiles.push_back(markerPath);
			}
		}
		std::sort(markerFiles.begin(), markerFiles.end());
		RestoreCounts counts;
		for (const auto& markerPath : markerFiles) {
			RestoreMarkerFile(markerPath, counts);
		}
		std::cout << "RESTORE-ALL DONE markers=" << markerFiles.size() << " removed=" << counts.restored << " cleaned=" << counts.cleaned << " conflicts=" << counts.conflicts << " failures=" << counts.failures << "\n";
		return (counts.conflicts == 0 && counts.failures == 0) ? 0 : 1;
	}

	/**
	 * @brief Removes tool-owned jobs and BakeOut folders for equipment that no longer exists.
	 *
	 * A job is orphaned when its equipment's target JSON is no longer present in the active
	 * MO2/Data view. Cleanup is refused while the job has swap marker entries, because those
	 * entries and the reference copy are the only way to restore the game's source textures.
	 */
	int RunOrphanCleanupMode(
		const Options& a_options,
		const std::vector<fs::path>& a_jobs,
		const TextureResolver& a_resolver,
		const fs::path& a_outDir,
		const fs::path& a_reportPath)
	{
		json report;
		report["schemaVersion"] = 1;
		report["kind"] = "StockingMaterialOrphanCleanup";
		report["tool"] = { { "name", WideToUtf8(kToolName) }, { "version", WideToUtf8(kToolVersion) } };
		report["jobsDir"] = PathToUtf8(a_options.jobsDir);
		report["outDir"] = PathToUtf8(a_outDir);
		report["removedJobs"] = json::array();
		report["removedOutputs"] = json::array();
		report["blocked"] = json::array();
		report["errors"] = json::array();
		report["skipped"] = json::array();

		int removedJobs = 0;
		int removedOutputs = 0;
		int blocked = 0;
		int errors = 0;

		std::set<std::wstring> knownJobStems;
		for (const fs::path& jobPath : a_jobs) {
			knownJobStems.insert(ToLower(jobPath.stem().wstring()));
		}

		auto hasActiveMarkers = [](const fs::path& a_markerPath, std::wstring& a_reason) -> bool {
			a_reason.clear();
			std::vector<SwapMarkerEntry> entries;
			std::wstring error;
			if (!LoadSwapMarkers(a_markerPath, entries, error)) {
				a_reason = L"无法读取替换 marker: " + error;
				return true;
			}
			if (!entries.empty()) {
				a_reason = L"仍有 " + std::to_wstring(entries.size()) + L" 个未恢复的替换 marker";
				return true;
			}
			std::error_code ec;
			if (fs::is_regular_file(a_markerPath, ec)) {
				try {
					if (ReadTextFile(a_markerPath).find("[entry]") != std::string::npos) {
						a_reason = L"替换 marker 含 [entry] 段但未解析出条目";
						return true;
					}
				} catch (const std::exception& e) {
					a_reason = L"无法读取替换 marker: " + Utf8ToWide(e.what());
					return true;
				}
			}
			return false;
		};

		for (const fs::path& jobPath : a_jobs) {
			try {
				const json job = json::parse(ReadTextFile(jobPath));
				if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
					report["skipped"].push_back({ { "jobFile", PathToUtf8(jobPath) }, { "reason", "unsupported job kind" } });
					continue;
				}
				if (job.value("schemaVersion", 0) != 1) {
					report["skipped"].push_back({ { "jobFile", PathToUtf8(jobPath) }, { "reason", "unsupported schemaVersion" } });
					continue;
				}

				const json& equipment = job.at("equipment");
				const std::string equipmentName = equipment.value("name", std::string());
				const std::string sourceFile = equipment.value("sourceFile", std::string());
				if (sourceFile.empty()) {
					report["skipped"].push_back({ { "jobFile", PathToUtf8(jobPath) },
						{ "reason", "equipment.sourceFile is empty; cannot verify the game target" } });
					continue;
				}

				std::wstring normalized;
				try {
					normalized = NormalizeVirtualPath(Utf8ToWide(sourceFile));
				} catch (const std::exception& e) {
					report["errors"].push_back({ { "jobFile", PathToUtf8(jobPath) },
						{ "reason", std::string("invalid equipment.sourceFile: ") + e.what() } });
					++errors;
					continue;
				}

				// The target JSON still exists: this equipment is active, not orphaned.
				if (a_resolver.Resolve(normalized)) {
					continue;
				}

				const fs::path outputDir = a_outDir / jobPath.stem();
				const fs::path markerPath = outputDir / kSwapMarkerFileName;
				std::wstring reason;
				if (hasActiveMarkers(markerPath, reason)) {
					report["blocked"].push_back({ { "jobFile", PathToUtf8(jobPath) },
						{ "equipment", equipmentName },
						{ "sourceFile", sourceFile },
						{ "outputDir", PathToUtf8(outputDir) },
						{ "reason", WideToUtf8(reason) } });
					++blocked;
					continue;
				}

				std::error_code ec;
				const bool removed = fs::remove(jobPath, ec);
				if (ec || !removed) {
					report["errors"].push_back({ { "jobFile", PathToUtf8(jobPath) },
						{ "reason", ec ? ec.message() : "job file was not found while cleaning" } });
					++errors;
					continue;
				}

				bool outputRemoved = false;
				if (fs::is_directory(outputDir, ec)) {
					fs::remove_all(outputDir, ec);
					if (ec) {
						report["errors"].push_back({ { "jobFile", PathToUtf8(jobPath) },
							{ "outputDir", PathToUtf8(outputDir) },
							{ "reason", "job removed but BakeOut cleanup failed: " + ec.message() } });
						++errors;
					} else {
						outputRemoved = true;
					}
				} else if (ec) {
					report["errors"].push_back({ { "jobFile", PathToUtf8(jobPath) },
						{ "outputDir", PathToUtf8(outputDir) },
						{ "reason", "could not inspect BakeOut directory: " + ec.message() } });
					++errors;
				}

				report["removedJobs"].push_back({ { "jobFile", PathToUtf8(jobPath) },
					{ "equipment", equipmentName },
					{ "sourceFile", sourceFile },
					{ "outputDir", PathToUtf8(outputDir) },
					{ "outputRemoved", outputRemoved } });
				++removedJobs;
			} catch (const std::exception& e) {
				report["errors"].push_back({ { "jobFile", PathToUtf8(jobPath) }, { "reason", e.what() } });
				++errors;
			}
		}

		// A job file may already be gone while its BakeOut folder remains. Remove those
		// tool-owned directories too, with the same marker safety check.
		std::error_code listEc;
		if (fs::is_directory(a_outDir, listEc)) {
			for (auto it = fs::directory_iterator(a_outDir, listEc), end = fs::directory_iterator();
				!listEc && it != end; it.increment(listEc)) {
				const fs::directory_entry& entry = *it;
				std::error_code entryEc;
				if (!entry.is_directory(entryEc)) {
					continue;
				}
				const std::wstring stem = ToLower(entry.path().filename().wstring());
				if (stem.rfind(L"bake_", 0) != 0 || knownJobStems.contains(stem)) {
					continue;
				}

				const fs::path markerPath = entry.path() / kSwapMarkerFileName;
				std::wstring reason;
				if (hasActiveMarkers(markerPath, reason)) {
					report["blocked"].push_back({ { "outputDir", PathToUtf8(entry.path()) },
						{ "reason", WideToUtf8(L"孤立输出：" + reason) } });
					++blocked;
					continue;
				}

				std::error_code removeEc;
				fs::remove_all(entry.path(), removeEc);
				if (removeEc) {
					report["errors"].push_back({ { "outputDir", PathToUtf8(entry.path()) },
						{ "reason", "orphan BakeOut cleanup failed: " + removeEc.message() } });
					++errors;
				} else {
					report["removedOutputs"].push_back({ { "outputDir", PathToUtf8(entry.path()) } });
					++removedOutputs;
				}
			}
		}
		if (listEc) {
			report["errors"].push_back({ { "reason", "could not enumerate BakeOut: " + listEc.message() } });
			++errors;
		}

		report["removedJobCount"] = removedJobs;
		report["removedOutputCount"] = removedOutputs;
		report["blockedCount"] = blocked;
		report["errorCount"] = errors;

		EnsureParentDirectory(a_reportPath);
		std::ofstream out(a_reportPath, std::ios::binary | std::ios::trunc);
		if (!out) {
			std::cerr << "ORPHAN cleanup report write failed: " << PathToUtf8(a_reportPath) << "\n";
			return 1;
		}
		const std::string text = report.dump(2);
		out.write(text.data(), static_cast<std::streamsize>(text.size()));
		if (!out.good()) {
			std::cerr << "ORPHAN cleanup report write failed: " << PathToUtf8(a_reportPath) << "\n";
			return 1;
		}

		std::cout << "ORPHAN CLEANUP removedJobs=" << removedJobs << " removedOutputs=" << removedOutputs << " blocked=" << blocked << " errors=" << errors << "\n";
		if (errors > 0) {
			return 1;
		}
		return blocked > 0 ? 3 : 0;
	}

	// ---------------------------------------------------------------------------------------------------------
	// CLI
	// ---------------------------------------------------------------------------------------------------------

	bool ParsePreviewSize(const std::wstring& a_text, int& a_out)
	{
		try {
			size_t consumed = 0;
			const int value = std::stoi(a_text, &consumed);
			if (consumed != a_text.size() || value < 16 || value > 32768) {
				return false;
			}
			a_out = value;
			return true;
		} catch (...) {
			return false;
		}
	}

	bool ParseOptions(int argc, wchar_t** argv, Options& a_options)
	{
		for (int i = 1; i < argc; ++i) {
			const std::wstring arg = argv[i];
			auto requireValue = [&](const wchar_t* a_name) -> std::wstring {
				if (i + 1 >= argc) {
					throw std::runtime_error(std::string("missing value for ") + WideToUtf8(a_name));
				}
				return argv[++i];
			};
			if (arg == L"--help" || arg == L"-h") {
				PrintUsage();
				return false;
			}
			if (arg == L"--job") {
				a_options.jobs.push_back(requireValue(L"--job"));
			} else if (arg == L"--jobs") {
				a_options.jobsDir = requireValue(L"--jobs");
			} else if (arg == L"--out") {
				a_options.outDir = requireValue(L"--out");
			} else if (arg == L"--mo2-root") {
				a_options.mo2Root = requireValue(L"--mo2-root");
			} else if (arg == L"--profile") {
				a_options.profile = requireValue(L"--profile");
			} else if (arg == L"--game-data") {
				a_options.gameData = requireValue(L"--game-data");
			} else if (arg == L"--data-root") {
				a_options.dataRoot = requireValue(L"--data-root");
			} else if (arg == L"--describe") {
				a_options.describePath = requireValue(L"--describe");
			} else if (arg == L"--cleanup-orphans") {
				a_options.cleanupOrphansReport = requireValue(L"--cleanup-orphans");
			} else if (arg == L"--swap") {
				a_options.swap = true;
			} else if (arg == L"--restore") {
				a_options.restore = true;
			} else if (arg == L"--restore-all") {
				a_options.restoreAll = true;
			} else if (arg == L"--only") {
				a_options.only.push_back(requireValue(L"--only"));
			} else if (arg == L"--exclude") {
				a_options.exclude.push_back(requireValue(L"--exclude"));
			} else if (arg == L"--preview-size") {
				if (!ParsePreviewSize(requireValue(L"--preview-size"), a_options.previewSize)) {
					throw std::runtime_error("invalid --preview-size");
				}
			} else if (arg == L"--cpu") {
				a_options.useGpu = false;
			} else {
				throw std::runtime_error("unknown argument: " + WideToUtf8(arg));
			}
		}
		return true;
	}
}

int wmain(int argc, wchar_t** argv)
{
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleCP(CP_UTF8);

	Options options;
	try {
		if (!ParseOptions(argc, argv, options)) {
			return 0;
		}
		const bool cleanupOrphans = !options.cleanupOrphansReport.empty();
		const int modeCount = (!options.describePath.empty() ? 1 : 0) + (cleanupOrphans ? 1 : 0) + (options.swap ? 1 : 0) +
		                      (options.restore ? 1 : 0) + (options.restoreAll ? 1 : 0);
		if (modeCount > 1) {
			throw std::runtime_error("choose only one of --describe, --cleanup-orphans, --swap, --restore, --restore-all");
		}
		if (cleanupOrphans && options.jobsDir.empty()) {
			throw std::runtime_error("--cleanup-orphans requires --jobs <BakeJobs dir>");
		}
		std::vector<fs::path> jobs;
		if (!options.restoreAll) {
			jobs = CollectJobs(options);
			if (jobs.empty() && !cleanupOrphans) {
				std::wcerr << L"No bake jobs selected. Use --job or --jobs.\n";
				return 2;
			}
		}

		// WIC (PNG/JPEG) requires COM to be initialized.
		const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const bool shouldCoUninitialize = SUCCEEDED(comHr);

		TextureResolver resolver = [&]() {
			if (!options.dataRoot.empty()) {
				const fs::path dataRoot = LeadingDataDir(options.dataRoot);
				if (!fs::is_directory(dataRoot)) {
					throw std::runtime_error("data root does not exist: " + PathToUtf8(dataRoot));
				}
				return TextureResolver::Direct(dataRoot);
			}
			if (!options.mo2Root.empty()) {
				const fs::path mo2Root = options.mo2Root;
				if (!fs::is_directory(mo2Root)) {
					throw std::runtime_error("MO2 root does not exist: " + PathToUtf8(mo2Root));
				}
				const Mo2Environment env = DetectMo2Environment(mo2Root, options.profile, options.gameData);
				std::cout << "MO2 profile: " << WideToUtf8(env.profileName) << " | mods: " << env.modDirs.size();
				if (!env.baseDataDir.empty()) {
					std::cout << " | game Data: " << PathToUtf8(env.baseDataDir);
				}
				std::cout << "\n";
				return TextureResolver::Mo2(env);
			}
			const fs::path fallback = fs::current_path() / L"Data";
			if (fs::is_directory(fallback)) {
				return TextureResolver::Direct(LeadingDataDir(fallback));
			}
			throw std::runtime_error("specify --mo2-root or --data-root (or run from a directory containing Data)");
		}();

		const fs::path outDir = InferOutputDirectory(options, jobs);
		if (cleanupOrphans) {
			const int cleaned = RunOrphanCleanupMode(options, jobs, resolver, outDir, options.cleanupOrphansReport);
			if (shouldCoUninitialize) {
				CoUninitialize();
			}
			return cleaned;
		}
		if (options.restoreAll) {
			const int restored = RunRestoreAllMode(outDir);
			if (shouldCoUninitialize) {
				CoUninitialize();
			}
			return restored;
		}
		if (!options.describePath.empty()) {
			const bool described = WritePathReport(options, jobs, resolver, outDir);
			if (shouldCoUninitialize) {
				CoUninitialize();
			}
			return described ? 0 : 2;
		}
		if (options.swap) {
			const int swapped = RunSwapMode(jobs, resolver, outDir);
			if (shouldCoUninitialize) {
				CoUninitialize();
			}
			return swapped;
		}
		if (options.restore) {
			const int restored = RunRestoreMode(jobs, outDir);
			if (shouldCoUninitialize) {
				CoUninitialize();
			}
			return restored;
		}
		std::error_code outEc;
		fs::create_directories(outDir, outEc);
		if (outEc) {
			throw std::runtime_error("cannot create output directory: " + PathToUtf8(outDir));
		}

		GpuContext gpu = CreateGpuContext(options.useGpu);
		if (options.useGpu) {
			std::cout << (gpu.device ? "GPU compression: available\n" : "GPU compression: unavailable; using CPU\n");
		} else {
			std::cout << "GPU compression: disabled\n";
		}

		int jobFailures = 0;
		int textureFailures = 0;
		int blockedJobs = 0;
		json summary;
		summary["schemaVersion"] = 1;
		summary["kind"] = "StockingMaterialBakeRun";
		summary["tool"] = { { "name", WideToUtf8(kToolName) }, { "version", WideToUtf8(kToolVersion) } };
		summary["jobs"] = json::array();
		for (const auto& jobPath : jobs) {
			std::cout << "=== " << PathToUtf8(jobPath) << " ===\n";
			{
				const fs::path jobOutDir = outDir / jobPath.stem();
				std::vector<SwapMarkerEntry> blockingMarkers;
				std::wstring markerError;
				const bool markersOk = LoadSwapMarkers(jobOutDir / kSwapMarkerFileName, blockingMarkers, markerError);
				if (!markersOk || !blockingMarkers.empty()) {
					const std::wstring reason = markersOk ? L"该装备仍有未恢复的替换 marker；请先恢复后再烘焙" : L"无法读取替换 marker: " + markerError;
					std::cout << "JOB BLOCKED: " << WideToUtf8(reason) << "\n";
					summary["jobs"].push_back({ { "jobFile", PathToUtf8(jobPath) },
						{ "status", "blocked" },
						{ "error", WideToUtf8(reason) } });
					++blockedJobs;
					continue;
				}
			}
			try {
				json manifest = ProcessJob(jobPath, options, outDir, resolver, gpu);
				json summaryEntry;
				summaryEntry["jobFile"] = PathToUtf8(jobPath);
				summaryEntry["equipment"] = manifest.value("equipment", json::object());
				summaryEntry["status"] = manifest.value("status", std::string());
				summaryEntry["baseColorTextureCount"] = manifest["textures"].size();
				summaryEntry["normalTextureCount"] = manifest["normalTextures"].size();
				summaryEntry["textureCount"] = manifest["textures"].size() + manifest["normalTextures"].size();
				summary["jobs"].push_back(summaryEntry);
				const std::string status = manifest.value("status", std::string());
				if (status == "partial" || status == "failed") {
					++jobFailures;
				}
				for (const char* listName : { "textures", "normalTextures" }) {
					for (const auto& texture : manifest[listName]) {
						if (texture.contains("error")) {
							++textureFailures;
						}
					}
				}
			} catch (const std::exception& e) {
				std::cout << "JOB FAILED: " << e.what() << "\n";
				++jobFailures;
				summary["jobs"].push_back({ { "jobFile", PathToUtf8(jobPath) }, { "status", "failed" }, { "error", e.what() } });
			}
		}
		summary["blockedJobs"] = blockedJobs;

		EnsureParentDirectory(outDir / L"summary.json");
		std::ofstream summaryOut(outDir / L"summary.json", std::ios::binary | std::ios::trunc);
		if (summaryOut) {
			const std::string text = summary.dump(2);
			summaryOut.write(text.data(), static_cast<std::streamsize>(text.size()));
		}

		std::cout << "Done. Output: " << PathToUtf8(outDir) << " | job failures: " << jobFailures << " | texture failures: " << textureFailures << "\n";
		if (shouldCoUninitialize) {
			CoUninitialize();
		}
		if (jobFailures == 0 && textureFailures == 0) {
			return blockedJobs == 0 ? 0 : 3;
		}
		return 1;
	} catch (const std::exception& e) {
		std::wcerr << L"ERROR: " << Utf8ToWide(e.what()) << L"\n";
		return 2;
	}
}
