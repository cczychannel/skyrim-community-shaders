// StockingBakeGUI - folder/equipment-group front end for StockingBake.exe.
//
// Reads StockingMaterial bake jobs from a folder, groups them by exported equipment
// task, shows every task's BaseColor textures, and runs StockingBake.exe for either
// the selected equipment or all discovered equipment.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE

#include <windows.h>

#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#pragma comment( \
	linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace
{
	constexpr wchar_t kWindowClass[] = L"StockingBakeGuiWindow";
	constexpr wchar_t kPathWindowClass[] = L"StockingBakePathWindow";
	constexpr wchar_t kWindowTitle[] = L"StockingBake 1.8.1 - 装备烘焙";
	constexpr UINT WM_BAKE_DONE = WM_APP + 1;

	enum ControlId : int
	{
		IDC_EXPORT_EDIT = 1001,
		IDC_EXPORT_BROWSE,
		IDC_OUTPUT_EDIT,
		IDC_OUTPUT_BROWSE,
		IDC_MO2_EDIT,
		IDC_MO2_BROWSE,
		IDC_SUMMARY,
		IDC_TREE,
		IDC_BAKE_SELECTED,
		IDC_BAKE_ALL,
		IDC_OPEN_OUTPUT,
		IDC_VIEW_PATHS,
		IDC_REFRESH,
		IDC_STATUS,
		IDC_LOG
	};

	enum PathControlId : int
	{
		IDC_PATH_LIST = 2001,
		IDC_PATH_SUMMARY,
		IDC_PATH_REFRESH,
		IDC_PATH_COPY_GAME,
		IDC_PATH_OPEN_GAME,
		IDC_PATH_OPEN_BAKED,
		IDC_PATH_STATUS,
		IDC_PATH_DETAILS,
		IDC_PATH_SWAP,
		IDC_PATH_RESTORE,
		IDC_PATH_RESTORE_ALL
	};

	constexpr int kClientWidth = 1040;
	constexpr int kClientHeight = 800;

	struct JobInfo
	{
		fs::path path;
		std::wstring equipment;
		uint32_t actorId = 0;
		std::wstring actorName;
		std::wstring presetId;
		std::wstring presetName;
		std::vector<std::wstring> textures;
		std::vector<std::wstring> normalTextures;
		bool orphanBlocked = false;
	};

	struct OrphanCleanupSummary
	{
		bool ran = false;
		int removedJobs = 0;
		int removedOutputs = 0;
		int blocked = 0;
		int errors = 0;
		std::vector<std::wstring> blockedJobFiles;
		std::vector<std::wstring> blockedOutputDirs;
		std::vector<std::wstring> errorMessages;
	};

	OrphanCleanupSummary RunOrphanCleanup(const std::wstring& a_exportDir, const std::wstring& a_outputDir, const std::wstring& a_mo2Root);

	struct PathEntry
	{
		std::wstring virtualPath;
		std::wstring dataPath;
		std::wstring resolvedPath;
		std::wstring provider;
		std::wstring bakedDDS;
		std::wstring replaceTarget;
		std::wstring writeMode;
		std::wstring markerFile;
		std::wstring swapState;
		std::wstring originalSourcePath;
		std::wstring referenceCopy;
		std::wstring replacedAt;
		std::wstring mapType;
		std::wstring bakeFreshReason;
		std::wstring sharedWithJob;
		std::wstring sharedWithTexture;
		bool resolved = false;
		bool bakedExists = false;
		bool bakeFresh = false;
	};

	struct PathGroup
	{
		std::wstring jobFile;
		std::wstring equipment;
		uint32_t actorId = 0;
		std::wstring actorName;
		std::wstring presetId;
		std::wstring presetName;
		std::vector<PathEntry> textures;
		bool orphanBlocked = false;
	};

	struct AppState
	{
		HINSTANCE instance = nullptr;
		HWND hwnd = nullptr;
		HWND exportEdit = nullptr;
		HWND exportBrowse = nullptr;
		HWND outputEdit = nullptr;
		HWND outputBrowse = nullptr;
		HWND mo2Edit = nullptr;
		HWND mo2Browse = nullptr;
		HWND summary = nullptr;
		HWND tree = nullptr;
		HWND bakeSelected = nullptr;
		HWND bakeAll = nullptr;
		HWND openOutput = nullptr;
		HWND viewPaths = nullptr;
		HWND refresh = nullptr;
		HWND status = nullptr;
		HWND log = nullptr;
		HFONT font = nullptr;
		std::vector<JobInfo> jobs;
		std::wstring cliPath;
		std::wstring configPath;
		std::wstring commandLineMo2Root;
		std::wstring detectedMo2Root;
		std::thread worker;
		bool busy = false;

		HWND pathWindow = nullptr;
		HWND pathList = nullptr;
		HWND pathSummary = nullptr;
		HWND pathRefresh = nullptr;
		HWND pathCopyGame = nullptr;
		HWND pathOpenGame = nullptr;
		HWND pathOpenBaked = nullptr;
		HWND pathStatus = nullptr;
		HWND pathDetails = nullptr;
		HWND pathSwap = nullptr;
		HWND pathRestore = nullptr;
		HWND pathRestoreAll = nullptr;
		std::vector<PathGroup> pathGroups;
		std::vector<std::pair<size_t, size_t>> pathRows;
	};

	AppState g;

	// ---------------------------------------------------------------------------------------------------------
	// Small helpers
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

	std::wstring ToLowerW(std::wstring a_text)
	{
		for (auto& ch : a_text) {
			ch = static_cast<wchar_t>(std::towlower(ch));
		}
		return a_text;
	}

	std::wstring QuoteArg(std::wstring_view a_text)
	{
		std::wstring result;
		result.push_back(L'"');
		for (wchar_t ch : a_text) {
			if (ch == L'"') {
				result.push_back(L'\\');
			}
			result.push_back(ch);
		}
		size_t trailingBackslashes = 0;
		for (auto it = a_text.rbegin(); it != a_text.rend() && *it == L'\\'; ++it) {
			++trailingBackslashes;
		}
		result.append(trailingBackslashes, L'\\');
		result.push_back(L'"');
		return result;
	}

	std::wstring GetWindowTextString(HWND a_hwnd)
	{
		const int length = GetWindowTextLengthW(a_hwnd);
		if (length <= 0) {
			return {};
		}
		std::wstring text(static_cast<size_t>(length) + 1, L'\0');
		GetWindowTextW(a_hwnd, text.data(), length + 1);
		text.resize(static_cast<size_t>(length));
		return text;
	}

	void SetWindowTextString(HWND a_hwnd, const std::wstring& a_text)
	{
		SetWindowTextW(a_hwnd, a_text.c_str());
	}

	std::wstring FormatActor(uint32_t a_actorId, const std::wstring& a_actorName)
	{
		wchar_t id[16]{};
		swprintf_s(id, L"%08X", a_actorId);
		if (!a_actorName.empty()) {
			return a_actorName + L" (" + id + L")";
		}
		if (a_actorId == 0x14) {
			return std::wstring(L"Player (") + id + L")";
		}
		return std::wstring(L"Actor (") + id + L")";
	}

	std::wstring FormatPreset(const JobInfo& a_job)
	{
		if (a_job.presetName.empty()) {
			return a_job.presetId.empty() ? L"(none)" : a_job.presetId;
		}
		if (a_job.presetId.empty() || a_job.presetName == a_job.presetId) {
			return a_job.presetName;
		}
		return a_job.presetName + L" (" + a_job.presetId + L")";
	}

	std::wstring FormatPathGroup(const PathGroup& a_group)
	{
		std::wstring preset = a_group.presetName;
		if (preset.empty()) {
			preset = a_group.presetId.empty() ? L"(none)" : a_group.presetId;
		} else if (!a_group.presetId.empty() && preset != a_group.presetId) {
			preset += L" (" + a_group.presetId + L")";
		}
		size_t baseColorCount = 0;
		size_t normalCount = 0;
		for (const PathEntry& entry : a_group.textures) {
			if (entry.mapType == L"normal") {
				++normalCount;
			} else {
				++baseColorCount;
			}
		}
		std::wstring textureCountLabel = std::to_wstring(baseColorCount) + L" 张 BaseColor";
		if (normalCount > 0) {
			textureCountLabel += L" + " + std::to_wstring(normalCount) + L" 张 Normal";
		} else {
			textureCountLabel = std::to_wstring(baseColorCount + normalCount) + L" 张贴图";
		}
		std::wstring text = a_group.equipment + L"  [" + FormatActor(a_group.actorId, a_group.actorName) + L"]  |  " + preset + L"  |  " +
		                    textureCountLabel;
		if (a_group.orphanBlocked) {
			text += L"  |  [孤立：请先恢复替换]";
		}
		return text;
	}

	bool HasJobFileSuffix(const fs::path& a_path)
	{
		const std::wstring name = ToLowerW(a_path.filename().wstring());
		return name.rfind(L"bake_", 0) == 0 && name.size() > 5 && name.substr(name.size() - 5) == L".json";
	}

	std::wstring DefaultOutputForExport(const std::wstring& a_exportDir)
	{
		const fs::path exportDir(a_exportDir);
		const fs::path parent = exportDir.parent_path();
		if (ToLowerW(exportDir.filename().wstring()) == L"bakejobs") {
			return (parent / L"BakeOut").wstring();
		}
		return (exportDir / L"BakeOut").wstring();
	}

	std::wstring GetExePath()
	{
		std::wstring buffer(MAX_PATH, L'\0');
		const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
		buffer.resize(length);
		return buffer;
	}

	std::wstring FindMo2RootNear(const fs::path& a_start)
	{
		std::error_code ec;
		fs::path directory = fs::absolute(a_start, ec);
		if (ec) {
			directory = a_start;
		}
		for (;;) {
			std::error_code checkEc;
			if (fs::is_regular_file(directory / L"ModOrganizer.exe", checkEc) ||
				fs::is_regular_file(directory / L"ModOrganizer.ini", checkEc)) {
				return directory.wstring();
			}
			if (directory == directory.root_path() || directory.empty()) {
				break;
			}
			directory = directory.parent_path();
		}
		return {};
	}

	std::wstring UserConfigPath(const fs::path& a_exeDir)
	{
		wchar_t localAppData[32768]{};
		const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, static_cast<DWORD>(std::size(localAppData)));
		if (length > 0 && length < std::size(localAppData)) {
			const fs::path configDir = fs::path(localAppData) / L"StockingBake";
			std::error_code ec;
			fs::create_directories(configDir, ec);
			if (!ec || fs::is_directory(configDir, ec)) {
				return (configDir / L"StockingBakeGUI.ini").wstring();
			}
		}
		return (a_exeDir / L"StockingBakeGUI.ini").wstring();
	}

	void MigrateLegacyConfig(const std::wstring& a_configPath, const fs::path& a_exeDir)
	{
		const fs::path legacy = a_exeDir / L"StockingBakeGUI.ini";
		const fs::path current(a_configPath);
		if (ToLowerW(legacy.wstring()) == ToLowerW(current.wstring())) {
			return;
		}
		std::error_code ec;
		if (fs::is_regular_file(current, ec)) {
			return;
		}
		if (fs::is_regular_file(legacy, ec)) {
			std::error_code copyEc;
			fs::copy_file(legacy, current, fs::copy_options::none, copyEc);
		}
	}

	std::wstring ParseCommandLineMo2Root()
	{
		int argc = 0;
		LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
		if (!argv) {
			return {};
		}
		std::wstring result;
		for (int i = 1; i < argc; ++i) {
			const std::wstring arg = argv[i];
			if (arg == L"--mo2-root" && i + 1 < argc) {
				result = argv[++i];
			} else if (arg.rfind(L"--mo2-root=", 0) == 0) {
				result = arg.substr(11);
			}
		}
		LocalFree(argv);
		return result;
	}

	std::wstring ReadIniString(const wchar_t* a_key, const std::wstring& a_default)
	{
		wchar_t buffer[4096]{};
		GetPrivateProfileStringW(L"StockingBake", a_key, a_default.c_str(), buffer, static_cast<DWORD>(std::size(buffer)), g.configPath.c_str());
		return std::wstring(buffer);
	}

	void SaveIniString(const wchar_t* a_key, const std::wstring& a_value)
	{
		WritePrivateProfileStringW(L"StockingBake", a_key, a_value.c_str(), g.configPath.c_str());
	}

	void LoadSettings()
	{
		std::wstring exportDir = ReadIniString(L"ExportDir", L"");
		std::wstring outputDir = ReadIniString(L"OutputDir", L"");
		const std::wstring savedMo2Root = ReadIniString(L"Mo2Root", L"");
		std::wstring mo2Root = savedMo2Root;
		if (!g.commandLineMo2Root.empty()) {
			mo2Root = g.commandLineMo2Root;
			if (savedMo2Root.empty() || ToLowerW(savedMo2Root) != ToLowerW(mo2Root)) {
				exportDir.clear();
				outputDir.clear();
			}
		} else {
			std::error_code ec;
			if (mo2Root.empty() || !fs::is_directory(mo2Root, ec)) {
				mo2Root = g.detectedMo2Root;
			}
		}
		if (exportDir.empty() && !mo2Root.empty()) {
			exportDir = (fs::path(mo2Root) / L"overwrite" / L"StockingMaterials" / L"BakeJobs").wstring();
		}
		if (outputDir.empty() && !exportDir.empty()) {
			outputDir = DefaultOutputForExport(exportDir);
		}
		if (outputDir.empty() && !mo2Root.empty()) {
			outputDir = (fs::path(mo2Root) / L"overwrite" / L"StockingMaterials" / L"BakeOut").wstring();
		}
		SetWindowTextString(g.exportEdit, exportDir);
		SetWindowTextString(g.outputEdit, outputDir);
		SetWindowTextString(g.mo2Edit, mo2Root);
	}

	void SaveSettings()
	{
		SaveIniString(L"ExportDir", GetWindowTextString(g.exportEdit));
		SaveIniString(L"OutputDir", GetWindowTextString(g.outputEdit));
		SaveIniString(L"Mo2Root", GetWindowTextString(g.mo2Edit));
	}

	// ---------------------------------------------------------------------------------------------------------
	// Folder picker
	// ---------------------------------------------------------------------------------------------------------

	bool PickFolder(const std::wstring& a_initialPath, std::wstring& a_outPath)
	{
		IFileOpenDialog* dialog = nullptr;
		HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
		if (FAILED(hr) || !dialog) {
			return false;
		}

		FILEOPENDIALOGOPTIONS options{};
		if (SUCCEEDED(dialog->GetOptions(&options))) {
			dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
		}

		if (!a_initialPath.empty()) {
			IShellItem* folder = nullptr;
			if (SUCCEEDED(SHCreateItemFromParsingName(a_initialPath.c_str(), nullptr, IID_PPV_ARGS(&folder))) && folder) {
				dialog->SetFolder(folder);
				folder->Release();
			}
		}

		bool picked = false;
		hr = dialog->Show(g.hwnd);
		if (SUCCEEDED(hr)) {
			IShellItem* result = nullptr;
			if (SUCCEEDED(dialog->GetResult(&result)) && result) {
				PWSTR path = nullptr;
				if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
					a_outPath = path;
					CoTaskMemFree(path);
					picked = true;
				}
				result->Release();
			}
		}
		dialog->Release();
		return picked;
	}

	// ---------------------------------------------------------------------------------------------------------
	// Job scanning
	// ---------------------------------------------------------------------------------------------------------

	std::wstring NormalizeNewlines(std::wstring a_text)
	{
		std::wstring result;
		result.reserve(a_text.size() + a_text.size() / 8);
		for (size_t i = 0; i < a_text.size(); ++i) {
			const wchar_t ch = a_text[i];
			if (ch == L'\r') {
				result.push_back(ch);
				if (i + 1 < a_text.size() && a_text[i + 1] == L'\n') {
					++i;
					result.push_back(L'\n');
				} else {
					result.push_back(L'\n');
				}
			} else if (ch == L'\n') {
				result.push_back(L'\r');
				result.push_back(L'\n');
			} else {
				result.push_back(ch);
			}
		}
		return result;
	}

	std::vector<JobInfo> ScanJobFiles(const std::wstring& a_exportDir, std::vector<std::wstring>& a_errors)
	{
		std::vector<JobInfo> jobs;
		std::error_code ec;
		const fs::path root(a_exportDir);
		if (a_exportDir.empty() || !fs::is_directory(root, ec)) {
			a_errors.push_back(L"导出目录不存在: " + a_exportDir);
			return jobs;
		}

		for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code dirEc;
			if (it->is_directory(dirEc)) {
				const std::wstring dirName = ToLowerW(it->path().filename().wstring());
				if (dirName == L"dds" || dirName == L"preview" || dirName == L"bakeout") {
					it.disable_recursion_pending();
				}
				continue;
			}
			if (!it->is_regular_file(dirEc) || !HasJobFileSuffix(it->path())) {
				continue;
			}

			try {
				const std::string text = [&]() {
					std::ifstream in(it->path(), std::ios::binary);
					if (!in) {
						throw std::runtime_error("无法打开文件");
					}
					return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				}();
				json job = json::parse(text);
				if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
					continue;
				}
				if (job.value("schemaVersion", 0) != 1) {
					a_errors.push_back(L"不支持的 schemaVersion: " + it->path().wstring());
					continue;
				}
				const json& equipment = job.at("equipment");
				JobInfo info;
				info.path = it->path();
				info.equipment = Utf8ToWide(equipment.value("name", std::string()));
				if (equipment.contains("targetActorFormID") && equipment["targetActorFormID"].is_number_integer()) {
					info.actorId = static_cast<uint32_t>(equipment["targetActorFormID"].get<int64_t>());
				}
				info.actorName = Utf8ToWide(equipment.value("targetActorName", std::string()));
				info.presetId = Utf8ToWide(equipment.value("presetId", std::string()));
				const json preset = job.value("preset", json::object());
				info.presetName = Utf8ToWide(preset.value("name", std::string()));
				if (equipment.contains("textures") && equipment["textures"].is_array()) {
					for (const auto& texture : equipment["textures"]) {
						if (texture.is_string()) {
							const std::wstring full = Utf8ToWide(texture.get<std::string>());
							const std::wstring fileName = fs::path(full).filename().wstring();
							info.textures.push_back(fileName.empty() ? full : fileName);
						}
					}
				}
				if (equipment.contains("normalTextures") && equipment["normalTextures"].is_array()) {
					for (const auto& texture : equipment["normalTextures"]) {
						if (texture.is_string()) {
							const std::wstring full = Utf8ToWide(texture.get<std::string>());
							const std::wstring fileName = fs::path(full).filename().wstring();
							info.normalTextures.push_back(fileName.empty() ? full : fileName);
						}
					}
				}
				if (info.equipment.empty()) {
					info.equipment = it->path().stem().wstring();
				}
				jobs.push_back(std::move(info));
			} catch (const std::exception& e) {
				a_errors.push_back(L"读取任务失败: " + it->path().wstring() + L"\n  " + Utf8ToWide(e.what()));
			}
		}
		if (ec) {
			a_errors.push_back(L"遍历导出目录时出错: " + root.wstring());
		}

		std::sort(jobs.begin(), jobs.end(), [](const JobInfo& a_left, const JobInfo& a_right) {
			const std::wstring leftEquipment = ToLowerW(a_left.equipment);
			const std::wstring rightEquipment = ToLowerW(a_right.equipment);
			if (leftEquipment != rightEquipment) {
				return leftEquipment < rightEquipment;
			}
			if (a_left.actorId != a_right.actorId) {
				return a_left.actorId < a_right.actorId;
			}
			const std::wstring leftPreset = ToLowerW(a_left.presetId);
			const std::wstring rightPreset = ToLowerW(a_right.presetId);
			if (leftPreset != rightPreset) {
				return leftPreset < rightPreset;
			}
			return ToLowerW(a_left.path.filename().wstring()) < ToLowerW(a_right.path.filename().wstring());
		});
		return jobs;
	}

	void UpdateControls()
	{
		const bool hasJobs = !g.jobs.empty();
		const bool hasSelection = g.tree && TreeView_GetSelection(g.tree) != nullptr;
		const bool busy = g.busy;

		EnableWindow(g.exportEdit, !busy);
		EnableWindow(g.exportBrowse, !busy);
		EnableWindow(g.outputEdit, !busy);
		EnableWindow(g.outputBrowse, !busy);
		EnableWindow(g.mo2Edit, !busy);
		EnableWindow(g.mo2Browse, !busy);
		EnableWindow(g.tree, !busy);
		EnableWindow(g.refresh, !busy);
		EnableWindow(g.bakeSelected, !busy && hasJobs && hasSelection);
		EnableWindow(g.bakeAll, !busy && hasJobs);
		EnableWindow(g.openOutput, !busy && !GetWindowTextString(g.outputEdit).empty());
		EnableWindow(g.viewPaths, !busy && hasJobs);
	}

	void SetStatus(const std::wstring& a_text)
	{
		if (g.status) {
			SetWindowTextString(g.status, a_text);
		}
	}

	void SetLog(const std::wstring& a_text)
	{
		if (!g.log) {
			return;
		}
		SetWindowTextString(g.log, NormalizeNewlines(a_text));
	}

	void InsertTreeRoot(const JobInfo& a_job, size_t a_index)
	{
		std::wstring label = a_job.equipment + L"  [" + FormatActor(a_job.actorId, a_job.actorName) + L"]  |  " + FormatPreset(a_job) + L"  |  " +
		                     std::to_wstring(a_job.textures.size()) + L" 张 BaseColor";
		if (!a_job.normalTextures.empty()) {
			label += L" + " + std::to_wstring(a_job.normalTextures.size()) + L" 张 Normal";
		}
		if (a_job.orphanBlocked) {
			label += L"  |  [孤立：游戏装备已删除，请先恢复替换]";
		}

		std::wstring mutableLabel = label;
		TVINSERTSTRUCTW insert{};
		insert.hParent = TVI_ROOT;
		insert.hInsertAfter = TVI_LAST;
		insert.item.mask = TVIF_TEXT | TVIF_PARAM;
		insert.item.pszText = mutableLabel.data();
		insert.item.lParam = static_cast<LPARAM>(a_index);
		const HTREEITEM root = TreeView_InsertItem(g.tree, &insert);
		if (!root) {
			return;
		}
		for (const auto& texture : a_job.textures) {
			std::wstring childText = texture;
			TVINSERTSTRUCTW child{};
			child.hParent = root;
			child.hInsertAfter = TVI_LAST;
			child.item.mask = TVIF_TEXT | TVIF_PARAM;
			child.item.pszText = childText.data();
			child.item.lParam = static_cast<LPARAM>(a_index);
			TreeView_InsertItem(g.tree, &child);
		}
		for (const auto& texture : a_job.normalTextures) {
			std::wstring childText = L"[Normal] " + texture;
			TVINSERTSTRUCTW child{};
			child.hParent = root;
			child.hInsertAfter = TVI_LAST;
			child.item.mask = TVIF_TEXT | TVIF_PARAM;
			child.item.pszText = childText.data();
			child.item.lParam = static_cast<LPARAM>(a_index);
			TreeView_InsertItem(g.tree, &child);
		}
		TreeView_Expand(g.tree, root, TVE_EXPAND);
	}

	void ScanJobs()
	{
		if (g.tree) {
			TreeView_DeleteAllItems(g.tree);
		}
		g.jobs.clear();

		const std::wstring exportDir = GetWindowTextString(g.exportEdit);
		const std::wstring outputDir = GetWindowTextString(g.outputEdit);
		const std::wstring mo2Root = GetWindowTextString(g.mo2Edit);
		OrphanCleanupSummary cleanup;
		if (!exportDir.empty() && !outputDir.empty() && !mo2Root.empty() && !g.cliPath.empty()) {
			cleanup = RunOrphanCleanup(exportDir, outputDir, mo2Root);
		}

		std::vector<std::wstring> errors;
		g.jobs = ScanJobFiles(exportDir, errors);
		for (JobInfo& job : g.jobs) {
			const std::wstring jobPath = ToLowerW(fs::path(job.path).lexically_normal().wstring());
			for (const std::wstring& blocked : cleanup.blockedJobFiles) {
				if (jobPath == ToLowerW(fs::path(blocked).lexically_normal().wstring())) {
					job.orphanBlocked = true;
					break;
				}
			}
		}

		size_t textureCount = 0;
		size_t normalCount = 0;
		size_t orphanCount = 0;
		for (size_t i = 0; i < g.jobs.size(); ++i) {
			textureCount += g.jobs[i].textures.size();
			normalCount += g.jobs[i].normalTextures.size();
			if (g.jobs[i].orphanBlocked) {
				++orphanCount;
			}
			InsertTreeRoot(g.jobs[i], i);
		}

		HTREEITEM firstRoot = g.jobs.empty() ? nullptr : TreeView_GetRoot(g.tree);
		if (firstRoot) {
			TreeView_SelectItem(g.tree, firstRoot);
		}

		std::wstring summary = L"当前目录：" + std::to_wstring(g.jobs.size()) + L" 个装备，" + std::to_wstring(textureCount) + L" 张 BaseColor";
		if (normalCount > 0) {
			summary += L" + " + std::to_wstring(normalCount) + L" 张 Normal";
		}
		if (orphanCount > 0) {
			summary += L"；其中 " + std::to_wstring(orphanCount) + L" 个为已删除装备、待恢复的孤立任务";
		}
		if (g.summary) {
			SetWindowTextString(g.summary, summary);
		}

		std::vector<std::wstring> logLines;
		if (cleanup.ran && (cleanup.removedJobs > 0 || cleanup.removedOutputs > 0)) {
			logLines.push_back(L"已自动清理 " + std::to_wstring(cleanup.removedJobs) + L" 个孤立任务、" +
							   std::to_wstring(cleanup.removedOutputs) + L" 个孤立输出目录。");
		}
		std::vector<std::wstring> orphanNames;
		for (const JobInfo& job : g.jobs) {
			if (job.orphanBlocked) {
				orphanNames.push_back(job.equipment + L" (" + job.path.stem().wstring() + L")");
			}
		}
		if (!orphanNames.empty()) {
			logLines.push_back(L"以下孤立任务对应的游戏装备已删除，但仍有未恢复的替换，暂未清理：");
			for (const std::wstring& name : orphanNames) {
				logLines.push_back(L"  - " + name);
			}
			logLines.push_back(L"请先在“游戏文件与替换”里恢复这些装备，再刷新工具。");
		}
		for (const std::wstring& blockedOutput : cleanup.blockedOutputDirs) {
			logLines.push_back(L"孤立输出目录因仍有未恢复的替换 marker 而保留：" + blockedOutput);
		}
		for (const std::wstring& error : errors) {
			logLines.push_back(error);
		}
		for (const std::wstring& error : cleanup.errorMessages) {
			logLines.push_back(error);
		}

		if (g.jobs.empty()) {
			logLines.push_back(L"这个目录里没有找到 bake_*.json 装备任务。");
		} else {
			std::wstring loaded = L"已载入 " + std::to_wstring(g.jobs.size()) + L" 个装备任务，共 " +
			                      std::to_wstring(textureCount) + L" 张 BaseColor";
			if (normalCount > 0) {
				loaded += L" + " + std::to_wstring(normalCount) + L" 张 Normal";
			}
			loaded += L"。";
			logLines.push_back(std::move(loaded));
		}

		std::wstring logText;
		for (size_t i = 0; i < logLines.size(); ++i) {
			if (i != 0) {
				logText += L"\n";
			}
			logText += logLines[i];
		}

		const bool hasBlockedOrphans = orphanCount > 0 || !cleanup.blockedOutputDirs.empty();
		if (hasBlockedOrphans) {
			SetStatus(L"有孤立任务因替换未恢复而保留，请先恢复并刷新。");
		} else if (!errors.empty() || !cleanup.errorMessages.empty()) {
			SetStatus(L"部分文件无法读取或清理失败，详见日志。");
		} else if (g.jobs.empty()) {
			SetStatus(L"未找到装备任务");
		} else {
			SetStatus(L"请选择一件装备后点“烘焙选中”，或点“烘焙全部”。");
		}
		SetLog(logText);
		UpdateControls();
	}

	// ---------------------------------------------------------------------------------------------------------
	// Process execution
	// ---------------------------------------------------------------------------------------------------------

	std::wstring FormatWin32Error(DWORD a_error)
	{
		wchar_t* message = nullptr;
		const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
			nullptr, a_error, 0, reinterpret_cast<LPWSTR>(&message), 0, nullptr);
		if (length && message) {
			std::wstring result(message, length);
			LocalFree(message);
			while (!result.empty() && (result.back() == L'\r' || result.back() == L'\n' || result.back() == L' ' || result.back() == L'.')) {
				result.pop_back();
			}
			return L"Win32 错误 " + std::to_wstring(a_error) + L": " + result;
		}
		return L"Win32 错误 " + std::to_wstring(a_error);
	}

	std::wstring ReadTextFileWide(const std::wstring& a_path)
	{
		std::ifstream in(fs::path(a_path), std::ios::binary);
		if (!in) {
			return {};
		}
		std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		std::wstring text = Utf8ToWide(bytes);
		return text;
	}

	std::string ReadFileBytes(const fs::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		if (!in) {
			return {};
		}
		return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	}

	bool MarkerFileHasEntries(const fs::path& a_markerPath, bool& a_readable)
	{
		a_readable = true;
		std::error_code ec;
		if (!fs::is_regular_file(a_markerPath, ec)) {
			return false;
		}
		std::ifstream in(a_markerPath, std::ios::binary);
		if (!in) {
			a_readable = false;
			return true;
		}
		const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		return text.find("[entry]") != std::string::npos;
	}

	std::wstring MakeTempFilePath(const wchar_t* a_prefix)
	{
		wchar_t tempDir[MAX_PATH]{};
		if (GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir) == 0) {
			return {};
		}
		wchar_t tempFile[MAX_PATH]{};
		if (GetTempFileNameW(tempDir, a_prefix, 0, tempFile) == 0) {
			return {};
		}
		return tempFile;
	}

	struct BakeThreadResult
	{
		bool ok = false;
		DWORD exitCode = 0;
		std::wstring log;
		std::wstring error;
	};

	struct BakeThreadParams
	{
		std::wstring cliPath;
		std::vector<std::wstring> jobPaths;
		std::wstring outDir;
		std::wstring mo2Root;
	};

	std::unique_ptr<BakeThreadResult> RunCliCapture(const std::wstring& a_cliPath, const std::wstring& a_arguments)
	{
		auto result = std::make_unique<BakeThreadResult>();
		std::error_code ec;
		if (!fs::is_regular_file(fs::path(a_cliPath), ec)) {
			result->error = L"找不到 StockingBake.exe：" + a_cliPath;
			return result;
		}
		const std::wstring commandLine = QuoteArg(a_cliPath) + L" " + a_arguments;
		wchar_t tempDir[MAX_PATH]{};
		if (GetTempPathW(static_cast<DWORD>(std::size(tempDir)), tempDir) == 0) {
			result->error = L"无法取得临时目录: " + FormatWin32Error(GetLastError());
			return result;
		}
		wchar_t tempFile[MAX_PATH]{};
		if (GetTempFileNameW(tempDir, L"sbk", 0, tempFile) == 0) {
			result->error = L"无法创建临时日志文件: " + FormatWin32Error(GetLastError());
			return result;
		}

		SECURITY_ATTRIBUTES sa{};
		sa.nLength = sizeof(sa);
		sa.bInheritHandle = TRUE;
		HANDLE logHandle = CreateFileW(tempFile, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
		if (logHandle == INVALID_HANDLE_VALUE) {
			result->error = L"无法打开临时日志文件: " + FormatWin32Error(GetLastError());
			DeleteFileW(tempFile);
			return result;
		}
		HANDLE nulHandle = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

		STARTUPINFOW si{};
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESTDHANDLES;
		si.hStdInput = nulHandle != INVALID_HANDLE_VALUE ? nulHandle : nullptr;
		si.hStdOutput = logHandle;
		si.hStdError = logHandle;

		PROCESS_INFORMATION pi{};
		std::wstring mutableCommandLine = commandLine;
		const BOOL created = CreateProcessW(a_cliPath.c_str(), mutableCommandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
		CloseHandle(logHandle);
		if (nulHandle != INVALID_HANDLE_VALUE) {
			CloseHandle(nulHandle);
		}
		if (!created) {
			result->error = L"无法启动 StockingBake.exe: " + FormatWin32Error(GetLastError());
			DeleteFileW(tempFile);
			return result;
		}

		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &result->exitCode);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);

		result->log = ReadTextFileWide(tempFile);
		DeleteFileW(tempFile);
		result->ok = result->exitCode == 0;
		return result;
	}

	OrphanCleanupSummary RunOrphanCleanup(const std::wstring& a_exportDir, const std::wstring& a_outputDir, const std::wstring& a_mo2Root)
	{
		OrphanCleanupSummary summary;
		if (a_exportDir.empty() || a_outputDir.empty() || a_mo2Root.empty() || g.cliPath.empty()) {
			return summary;
		}

		const std::wstring reportPath = MakeTempFilePath(L"sbo");
		if (reportPath.empty()) {
			summary.errorMessages.push_back(L"无法创建孤立清理报告临时文件: " + FormatWin32Error(GetLastError()));
			return summary;
		}

		const std::wstring arguments = L"--jobs " + QuoteArg(a_exportDir) + L" --out " + QuoteArg(a_outputDir) + L" --mo2-root " +
		                               QuoteArg(a_mo2Root) + L" --cleanup-orphans " + QuoteArg(reportPath);
		const std::unique_ptr<BakeThreadResult> result = RunCliCapture(g.cliPath, arguments);
		const std::string text = ReadFileBytes(fs::path(reportPath));
		DeleteFileW(reportPath.c_str());

		if (!result) {
			summary.errorMessages.push_back(L"孤立清理进程没有返回结果。");
			return summary;
		}
		if (!result->error.empty()) {
			summary.errorMessages.push_back(result->error);
		}
		if (text.empty()) {
			summary.errorMessages.push_back(L"孤立清理没有生成报告（CLI 退出码 " + std::to_wstring(result->exitCode) + L"）。");
			if (!result->log.empty()) {
				summary.errorMessages.push_back(result->log);
			}
			return summary;
		}

		try {
			const json report = json::parse(text);
			if (report.value("kind", std::string()) != "StockingMaterialOrphanCleanup") {
				throw std::runtime_error("孤立清理报告 kind 不匹配");
			}
			summary.ran = true;
			summary.removedJobs = report.value("removedJobCount", 0);
			summary.removedOutputs = report.value("removedOutputCount", 0);
			summary.blocked = report.value("blockedCount", 0);
			summary.errors = report.value("errorCount", 0);

			if (report.contains("blocked") && report["blocked"].is_array()) {
				for (const auto& entry : report["blocked"]) {
					const std::string jobFile = entry.value("jobFile", std::string());
					const std::string outputDir = entry.value("outputDir", std::string());
					if (!jobFile.empty()) {
						summary.blockedJobFiles.push_back(Utf8ToWide(jobFile));
					} else if (!outputDir.empty()) {
						summary.blockedOutputDirs.push_back(Utf8ToWide(outputDir));
					}
				}
			}
			if (report.contains("errors") && report["errors"].is_array()) {
				for (const auto& entry : report["errors"]) {
					const std::string reason = entry.value("reason", std::string());
					const std::string jobFile = entry.value("jobFile", std::string());
					const std::string outputDir = entry.value("outputDir", std::string());
					std::wstring message = L"孤立清理错误";
					if (!jobFile.empty()) {
						message += L" (" + Utf8ToWide(jobFile) + L")";
					} else if (!outputDir.empty()) {
						message += L" (" + Utf8ToWide(outputDir) + L")";
					}
					if (!reason.empty()) {
						message += L": " + Utf8ToWide(reason);
					}
					summary.errorMessages.push_back(std::move(message));
				}
			}
			if (result->exitCode != 0 && result->exitCode != 3 && summary.errorMessages.empty()) {
				summary.errorMessages.push_back(L"孤立清理退出码 " + std::to_wstring(result->exitCode));
			}
		} catch (const std::exception& e) {
			summary.errorMessages.push_back(L"孤立清理报告解析失败: " + Utf8ToWide(e.what()));
		}
		return summary;
	}

	std::unique_ptr<BakeThreadResult> RunBakeProcess(const BakeThreadParams& a_params)
	{
		auto result = std::make_unique<BakeThreadResult>();
		if (a_params.jobPaths.empty()) {
			result->error = L"没有可烘焙的装备任务。";
			return result;
		}
		if (a_params.outDir.empty()) {
			result->error = L"输出目录为空。";
			return result;
		}
		if (a_params.mo2Root.empty()) {
			result->error = L"MO2 根目录为空。";
			return result;
		}
		std::wstring arguments = L"--out " + QuoteArg(a_params.outDir) + L" --mo2-root " + QuoteArg(a_params.mo2Root);
		for (const auto& jobPath : a_params.jobPaths) {
			arguments += L" --job " + QuoteArg(jobPath);
		}
		return RunCliCapture(a_params.cliPath, arguments);
	}

	void OnBakeComplete(LPARAM a_lparam)
	{
		std::unique_ptr<BakeThreadResult> result(reinterpret_cast<BakeThreadResult*>(a_lparam));
		if (g.worker.joinable()) {
			g.worker.join();
		}
		g.busy = false;
		if (!result) {
			SetStatus(L"烘焙线程没有返回结果。");
			UpdateControls();
			return;
		}
		if (!result->error.empty()) {
			SetLog(result->error);
			SetStatus(L"烘焙失败：" + result->error);
			MessageBoxW(g.hwnd, result->error.c_str(), L"StockingBake", MB_ICONERROR | MB_OK);
		} else if (result->ok) {
			std::wstring log = result->log;
			if (log.empty()) {
				log = L"烘焙完成。";
			}
			SetLog(log);
			SetStatus(L"烘焙完成（退出码 0）。");
		} else if (result->exitCode == 3) {
			SetLog(result->log);
			SetStatus(L"有装备仍处于已替换状态，已跳过烘焙；请先恢复。");
		} else {
			SetLog(result->log);
			SetStatus(L"烘焙结束但有错误（退出码 " + std::to_wstring(result->exitCode) + L"）。");
		}
		UpdateControls();
	}

	void StartBake(std::vector<fs::path> a_jobs)
	{
		if (g.busy) {
			return;
		}
		if (a_jobs.empty()) {
			MessageBoxW(g.hwnd, L"没有可烘焙的装备。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const std::wstring outDir = GetWindowTextString(g.outputEdit);
		const std::wstring mo2Root = GetWindowTextString(g.mo2Edit);
		if (outDir.empty()) {
			MessageBoxW(g.hwnd, L"请填写输出目录。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		if (mo2Root.empty()) {
			MessageBoxW(g.hwnd, L"请填写 MO2 根目录。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}

		// The game may have deleted equipment since the last scan. Resync and clean orphaned
		// jobs before deciding what can be baked.
		ScanJobs();
		{
			std::vector<fs::path> stillPresent;
			for (const fs::path& jobPath : a_jobs) {
				std::error_code existsEc;
				if (fs::is_regular_file(jobPath, existsEc)) {
					stillPresent.push_back(jobPath);
				}
			}
			if (stillPresent.empty()) {
				MessageBoxW(g.hwnd, L"选中的任务已被清理：对应的游戏装备已删除。请从刷新后的列表重新选择。",
					L"StockingBake", MB_ICONINFORMATION | MB_OK);
				return;
			}
			a_jobs = std::move(stillPresent);
		}

		auto jobDisplayName = [](const fs::path& a_jobPath) {
			for (const JobInfo& job : g.jobs) {
				if (ToLowerW(job.path.wstring()) == ToLowerW(a_jobPath.wstring())) {
					return job.equipment;
				}
			}
			return a_jobPath.stem().wstring();
		};
		auto isOrphanBlocked = [](const fs::path& a_jobPath) {
			for (const JobInfo& job : g.jobs) {
				if (ToLowerW(job.path.wstring()) == ToLowerW(a_jobPath.wstring())) {
					return job.orphanBlocked;
				}
			}
			return false;
		};

		std::vector<fs::path> runnableJobs;
		std::vector<std::wstring> markerBlocked;
		std::vector<std::wstring> orphanBlocked;
		for (const fs::path& jobPath : a_jobs) {
			if (isOrphanBlocked(jobPath)) {
				orphanBlocked.push_back(jobDisplayName(jobPath));
				continue;
			}
			bool readable = true;
			const fs::path markerPath = fs::path(outDir) / jobPath.stem() / L"swap_markers.txt";
			if (MarkerFileHasEntries(markerPath, readable) || !readable) {
				markerBlocked.push_back(jobDisplayName(jobPath));
			} else {
				runnableJobs.push_back(jobPath);
			}
		}
		if (!markerBlocked.empty() || !orphanBlocked.empty()) {
			std::wstring message;
			if (!markerBlocked.empty()) {
				message += L"以下装备仍有未还原的替换：\n";
				for (const std::wstring& name : markerBlocked) {
					message += L"  " + name + L"\n";
				}
			}
			if (!orphanBlocked.empty()) {
				if (!message.empty()) {
					message += L"\n";
				}
				message += L"以下孤立任务对应的游戏装备已删除；请先恢复替换，再刷新工具清理：\n";
				for (const std::wstring& name : orphanBlocked) {
					message += L"  " + name + L"\n";
				}
			}
			if (runnableJobs.empty()) {
				message += L"\n无法继续烘焙。";
				MessageBoxW(g.hwnd, message.c_str(), L"StockingBake", MB_ICONINFORMATION | MB_OK);
				return;
			}
			message += L"\n将跳过这些任务，继续烘焙其余 " + std::to_wstring(runnableJobs.size()) + L" 个任务。";
			MessageBoxW(g.hwnd, message.c_str(), L"StockingBake", MB_ICONINFORMATION | MB_OK);
			a_jobs = std::move(runnableJobs);
		}

		auto params = std::make_unique<BakeThreadParams>();
		params->cliPath = g.cliPath;
		params->outDir = outDir;
		params->mo2Root = mo2Root;
		params->jobPaths.reserve(a_jobs.size());
		for (const auto& job : a_jobs) {
			params->jobPaths.push_back(job.wstring());
		}

		g.busy = true;
		SetLog(L"");
		SetStatus(L"正在烘焙 " + std::to_wstring(params->jobPaths.size()) + L" 个任务...");
		UpdateControls();

		try {
			g.worker = std::thread([raw = params.release()]() {
				std::unique_ptr<BakeThreadParams> owned(raw);
				std::unique_ptr<BakeThreadResult> result;
				try {
					result = RunBakeProcess(*owned);
				} catch (const std::exception& e) {
					result = std::make_unique<BakeThreadResult>();
					result->error = L"烘焙线程异常: " + Utf8ToWide(e.what());
				} catch (...) {
					result = std::make_unique<BakeThreadResult>();
					result->error = L"烘焙线程发生未知异常。";
				}
				if (!PostMessageW(g.hwnd, WM_BAKE_DONE, 0, reinterpret_cast<LPARAM>(result.get()))) {
					return;
				}
				result.release();
			});
		} catch (const std::exception& e) {
			g.busy = false;
			SetStatus(L"无法启动烘焙线程: " + Utf8ToWide(e.what()));
			MessageBoxW(g.hwnd, Utf8ToWide(e.what()).c_str(), L"StockingBake", MB_ICONERROR | MB_OK);
			UpdateControls();
		}
	}

	std::optional<size_t> GetSelectedJobIndex()
	{
		if (!g.tree) {
			return std::nullopt;
		}
		const HTREEITEM selection = TreeView_GetSelection(g.tree);
		if (!selection) {
			return std::nullopt;
		}
		TVITEMW item{};
		item.mask = TVIF_PARAM;
		item.hItem = selection;
		if (!TreeView_GetItem(g.tree, &item)) {
			return std::nullopt;
		}
		const size_t index = static_cast<size_t>(item.lParam);
		if (index >= g.jobs.size()) {
			return std::nullopt;
		}
		return index;
	}

	void BakeSelected()
	{
		if (!g.tree) {
			return;
		}
		HTREEITEM selection = TreeView_GetSelection(g.tree);
		if (!selection) {
			MessageBoxW(g.hwnd, L"请先在列表里选择一件装备。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		TVITEMW item{};
		item.mask = TVIF_PARAM;
		item.hItem = selection;
		if (!TreeView_GetItem(g.tree, &item)) {
			return;
		}
		const size_t index = static_cast<size_t>(item.lParam);
		if (index >= g.jobs.size()) {
			return;
		}
		StartBake({ g.jobs[index].path });
	}

	void BakeAll()
	{
		std::vector<fs::path> jobs;
		jobs.reserve(g.jobs.size());
		for (const auto& job : g.jobs) {
			jobs.push_back(job.path);
		}
		StartBake(std::move(jobs));
	}

	void OpenOutputFolder()
	{
		const std::wstring output = GetWindowTextString(g.outputEdit);
		if (output.empty()) {
			return;
		}
		std::error_code ec;
		if (!fs::is_directory(output, ec)) {
			MessageBoxW(g.hwnd, L"输出目录还不存在，请先烘焙。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		ShellExecuteW(g.hwnd, L"open", output.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	// ---------------------------------------------------------------------------------------------------------
	// Window creation
	// ---------------------------------------------------------------------------------------------------------

	HWND CreateChildControl(HWND a_parent, const wchar_t* a_class, const wchar_t* a_text, DWORD a_style, DWORD a_exStyle, int a_id, int a_x, int a_y, int a_width, int a_height)
	{
		HWND child = CreateWindowExW(a_exStyle, a_class, a_text, WS_CHILD | WS_VISIBLE | a_style, a_x, a_y, a_width, a_height, a_parent,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(a_id)), g.instance, nullptr);
		if (child && g.font) {
			SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
		}
		return child;
	}

	HWND CreateChildWindow(const wchar_t* a_class, const wchar_t* a_text, DWORD a_style, DWORD a_exStyle, int a_id, int a_x, int a_y, int a_width, int a_height)
	{
		return CreateChildControl(g.hwnd, a_class, a_text, a_style, a_exStyle, a_id, a_x, a_y, a_width, a_height);
	}

	// ---------------------------------------------------------------------------------------------------------
	// Game file path window
	// ---------------------------------------------------------------------------------------------------------

	void UpdatePathDetails();

	bool BuildPathGroupsFromCli(std::vector<PathGroup>& a_outGroups, std::wstring& a_error)
	{
		if (g.jobs.empty()) {
			a_error = L"当前目录没有可查看的装备任务。";
			return false;
		}
		const std::wstring outputDir = GetWindowTextString(g.outputEdit);
		const std::wstring mo2Root = GetWindowTextString(g.mo2Edit);
		if (outputDir.empty()) {
			a_error = L"输出目录为空。";
			return false;
		}
		if (mo2Root.empty()) {
			a_error = L"MO2 根目录为空。";
			return false;
		}
		const std::wstring reportPath = MakeTempFilePath(L"sbr");
		if (reportPath.empty()) {
			a_error = L"无法创建临时路径报告文件: " + FormatWin32Error(GetLastError());
			return false;
		}
		auto cleanup = [&]() {
			DeleteFileW(reportPath.c_str());
		};
		std::wstring arguments = L"--out " + QuoteArg(outputDir) + L" --mo2-root " + QuoteArg(mo2Root) + L" --describe " + QuoteArg(reportPath);
		for (const auto& job : g.jobs) {
			arguments += L" --job " + QuoteArg(job.path.wstring());
		}
		const std::unique_ptr<BakeThreadResult> run = RunCliCapture(g.cliPath, arguments);
		if (!run) {
			cleanup();
			a_error = L"路径报告进程没有返回结果。";
			return false;
		}
		if (!run->error.empty()) {
			cleanup();
			a_error = run->error;
			return false;
		}
		if (!run->ok) {
			cleanup();
			a_error = run->log.empty() ? (L"路径报告失败（退出码 " + std::to_wstring(run->exitCode) + L"）。") : run->log;
			return false;
		}

		std::vector<PathGroup> parsed;
		try {
			const std::string text = ReadFileBytes(fs::path(reportPath));
			if (text.empty()) {
				throw std::runtime_error("路径报告文件为空");
			}
			const json report = json::parse(text);
			if (report.value("kind", std::string()) != "StockingMaterialPathReport") {
				throw std::runtime_error("路径报告 kind 不匹配");
			}
			for (const auto& jobReport : report.at("jobs")) {
				PathGroup group;
				group.jobFile = Utf8ToWide(jobReport.value("jobFile", std::string()));
				const json equipment = jobReport.value("equipment", json::object());
				group.equipment = Utf8ToWide(equipment.value("name", std::string()));
				if (equipment.contains("targetActorFormID") && equipment["targetActorFormID"].is_number_integer()) {
					group.actorId = static_cast<uint32_t>(equipment["targetActorFormID"].get<int64_t>());
				}
				group.actorName = Utf8ToWide(equipment.value("targetActorName", std::string()));
				group.presetId = Utf8ToWide(equipment.value("presetId", std::string()));
				const json preset = jobReport.value("preset", json::object());
				group.presetName = Utf8ToWide(preset.value("name", std::string()));
				const auto appendEntries = [&](const json& a_list, const std::wstring& a_defaultMapType) {
					if (!a_list.is_array()) {
						return;
					}
					for (const auto& textureReport : a_list) {
						PathEntry entry;
						entry.mapType = Utf8ToWide(textureReport.value("mapType", std::string()));
						if (entry.mapType.empty()) {
							entry.mapType = a_defaultMapType;
						}
						entry.bakeFresh = textureReport.value("bakeFresh", false);
						entry.bakeFreshReason = Utf8ToWide(textureReport.value("bakeFreshReason", std::string()));
						entry.sharedWithJob = Utf8ToWide(textureReport.value("sharedMarkerJob", std::string()));
						entry.sharedWithTexture = Utf8ToWide(textureReport.value("sharedMarkerTexture", std::string()));
						entry.virtualPath = Utf8ToWide(textureReport.value("dataPath", std::string()));
						if (entry.virtualPath.empty()) {
							entry.virtualPath = Utf8ToWide(textureReport.value("virtualPath", std::string()));
						}
						entry.resolved = textureReport.value("resolved", false);
						entry.resolvedPath = Utf8ToWide(textureReport.value("resolvedPath", std::string()));
						entry.provider = Utf8ToWide(textureReport.value("provider", std::string()));
						entry.bakedDDS = Utf8ToWide(textureReport.value("bakedDDS", std::string()));
						entry.replaceTarget = Utf8ToWide(textureReport.value("replaceTarget", std::string()));
						if (entry.replaceTarget.empty()) {
							entry.replaceTarget = Utf8ToWide(textureReport.value("overwritePath", std::string()));
						}
						entry.writeMode = Utf8ToWide(textureReport.value("writeMode", std::string()));
						if (entry.writeMode.empty()) {
							entry.writeMode = L"live";
						}
						entry.markerFile = Utf8ToWide(textureReport.value("markerFile", std::string()));
						entry.swapState = Utf8ToWide(textureReport.value("swapState", std::string()));
						entry.originalSourcePath = Utf8ToWide(textureReport.value("originalSourcePath", std::string()));
						entry.referenceCopy = Utf8ToWide(textureReport.value("referenceCopy", std::string()));
						entry.replacedAt = Utf8ToWide(textureReport.value("replacedAt", std::string()));
						entry.bakedExists = textureReport.value("bakedExists", false);
						group.textures.push_back(std::move(entry));
					}
				};
				appendEntries(jobReport.value("textures", json::array()), L"baseColor");
				appendEntries(jobReport.value("normalTextures", json::array()), L"normal");
				parsed.push_back(std::move(group));
			}
		} catch (const std::exception& e) {
			cleanup();
			a_error = L"读取路径报告失败: " + Utf8ToWide(e.what());
			return false;
		}
		cleanup();

		// Keep the same order as the main equipment window.
		std::vector<PathGroup> ordered;
		ordered.reserve(parsed.size());
		for (const auto& job : g.jobs) {
			const std::wstring wanted = ToLowerW(job.path.wstring());
			auto match = std::find_if(parsed.begin(), parsed.end(), [&](const PathGroup& group) {
				return ToLowerW(group.jobFile) == wanted;
			});
			if (match != parsed.end()) {
				match->orphanBlocked = job.orphanBlocked;
				ordered.push_back(std::move(*match));
				parsed.erase(match);
			}
		}
		for (auto& group : parsed) {
			ordered.push_back(std::move(group));
		}
		a_outGroups = std::move(ordered);
		return true;
	}

	void PopulatePathWindow()
	{
		if (!g.pathList) {
			return;
		}
		std::optional<size_t> preferredGroup;
		if (const int selectedRow = ListView_GetNextItem(g.pathList, -1, LVNI_SELECTED); selectedRow >= 0 && static_cast<size_t>(selectedRow) < g.pathRows.size()) {
			preferredGroup = g.pathRows[static_cast<size_t>(selectedRow)].first;
		}
		ListView_DeleteAllItems(g.pathList);
		ListView_RemoveAllGroups(g.pathList);
		g.pathRows.clear();

		size_t resolvedCount = 0;
		size_t bakedCount = 0;
		size_t replacedCount = 0;
		size_t conflictCount = 0;
		size_t baseColorCount = 0;
		size_t normalCount = 0;
		size_t staleCount = 0;
		size_t sharedCount = 0;
		for (size_t gi = 0; gi < g.pathGroups.size(); ++gi) {
			const PathGroup& group = g.pathGroups[gi];
			std::wstring headerText = FormatPathGroup(group);
			LVGROUP groupInfo{};
			groupInfo.cbSize = sizeof(groupInfo);
			groupInfo.mask = LVGF_HEADER | LVGF_GROUPID | LVGF_ALIGN;
			groupInfo.pszHeader = headerText.data();
			groupInfo.iGroupId = static_cast<int>(gi + 1);
			groupInfo.uAlign = LVGA_HEADER_LEFT;
			ListView_InsertGroup(g.pathList, -1, &groupInfo);

			for (size_t ei = 0; ei < group.textures.size(); ++ei) {
				const PathEntry& entry = group.textures[ei];
				const int row = static_cast<int>(g.pathRows.size());
				std::wstring virtualText = (entry.mapType == L"normal" ? L"[Normal] " : L"[BaseColor] ") + entry.virtualPath;
				std::wstring gamePathText = entry.resolved ? entry.resolvedPath : L"（游戏文件未找到）";
				std::wstring providerText = entry.provider;
				std::wstring bakedText = entry.bakedDDS;
				std::wstring stateText;
				if (!entry.sharedWithJob.empty()) {
					stateText = L"共享冲突";
				} else if (entry.swapState == L"conflict") {
					stateText = L"冲突";
				} else if (entry.swapState == L"unavailable") {
					stateText = L"不可替换";
				} else if (!entry.resolved) {
					stateText = L"未找到";
				} else if (!entry.bakedExists) {
					stateText = L"未烘焙";
				} else if (!entry.bakeFresh) {
					stateText = entry.swapState == L"replaced" ? L"已替换/过期" : L"烘焙过期";
				} else if (entry.swapState == L"replaced") {
					stateText = L"已替换";
				} else {
					stateText = L"未替换";
				}

				LVITEMW item{};
				item.mask = LVIF_TEXT | LVIF_GROUPID;
				item.iItem = row;
				item.iGroupId = static_cast<int>(gi + 1);
				item.pszText = virtualText.data();
				if (ListView_InsertItem(g.pathList, &item) < 0) {
					continue;
				}
				ListView_SetItemText(g.pathList, row, 1, gamePathText.data());
				ListView_SetItemText(g.pathList, row, 2, providerText.data());
				ListView_SetItemText(g.pathList, row, 3, bakedText.data());
				ListView_SetItemText(g.pathList, row, 4, stateText.data());
				g.pathRows.push_back({ gi, ei });
				if (entry.mapType == L"normal") {
					++normalCount;
				} else {
					++baseColorCount;
				}
				if (entry.resolved) {
					++resolvedCount;
				}
				if (entry.bakedExists) {
					++bakedCount;
				}
				if (!entry.bakeFresh && entry.bakedExists) {
					++staleCount;
				}
				if (!entry.sharedWithJob.empty()) {
					++sharedCount;
				}
				if (entry.swapState == L"replaced") {
					++replacedCount;
				} else if (entry.swapState == L"conflict") {
					++conflictCount;
				}
			}
		}

		if (g.pathSummary) {
			std::wstring summary = L"当前目录：" + std::to_wstring(g.pathGroups.size()) + L" 个装备，" + std::to_wstring(baseColorCount) + L" 张 BaseColor";
			if (normalCount > 0) {
				summary += L" + " + std::to_wstring(normalCount) + L" 张 Normal";
			}
			summary += L"；已解析 " + std::to_wstring(resolvedCount) + L" 个；已替换 " + std::to_wstring(replacedCount) + L" 个；冲突 " +
			           std::to_wstring(conflictCount) + L" 个；烘焙存在 " + std::to_wstring(bakedCount) + L" 个";
			if (staleCount > 0) {
				summary += L"；烘焙过期 " + std::to_wstring(staleCount) + L" 个";
			}
			if (sharedCount > 0) {
				summary += L"；共享冲突 " + std::to_wstring(sharedCount) + L" 个";
			}
			SetWindowTextString(g.pathSummary, summary);
		}
		if (g.pathStatus) {
			SetWindowTextString(g.pathStatus, L"实时模式：直接改写当前胜出的 mod/Data 源文件；原图备份到 BakeOut\\<job>\\original；切换装备/重读贴图后生效。已替换会更新内容且不改路径。");
		}

		if (!g.pathRows.empty()) {
			int targetRow = 0;
			std::optional<size_t> selectedGroup = preferredGroup;
			if (!selectedGroup) {
				selectedGroup = GetSelectedJobIndex();
			}
			if (selectedGroup && *selectedGroup < g.pathGroups.size()) {
				for (size_t row = 0; row < g.pathRows.size(); ++row) {
					if (g.pathRows[row].first == *selectedGroup) {
						targetRow = static_cast<int>(row);
						break;
					}
				}
			}
			ListView_SetItemState(g.pathList, targetRow, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
			ListView_EnsureVisible(g.pathList, targetRow, FALSE);
		}
		UpdatePathDetails();
	}

	const PathEntry* GetSelectedPathEntry()
	{
		if (!g.pathList) {
			return nullptr;
		}
		const int row = ListView_GetNextItem(g.pathList, -1, LVNI_SELECTED);
		if (row < 0 || static_cast<size_t>(row) >= g.pathRows.size()) {
			return nullptr;
		}
		const auto [groupIndex, entryIndex] = g.pathRows[static_cast<size_t>(row)];
		if (groupIndex >= g.pathGroups.size() || entryIndex >= g.pathGroups[groupIndex].textures.size()) {
			return nullptr;
		}
		return &g.pathGroups[groupIndex].textures[entryIndex];
	}

	std::wstring SwapStateDisplay(const PathEntry& a_entry)
	{
		if (a_entry.swapState == L"replaced") {
			return L"已替换";
		}
		if (a_entry.swapState == L"conflict") {
			return L"冲突（目标源文件与标记不一致，或被更高优先级文件遮挡）";
		}
		if (a_entry.swapState == L"unavailable") {
			return L"不可用（未通过 MO2 解析）";
		}
		if (!a_entry.bakedExists) {
			return L"未替换（尚未烘焙）";
		}
		return L"未替换（可替换）";
	}

	void UpdatePathDetails()
	{
		if (!g.pathDetails) {
			return;
		}
		const PathEntry* entry = GetSelectedPathEntry();
		if (!entry) {
			SetWindowTextString(g.pathDetails, L"选择一行贴图查看完整路径。");
			return;
		}
		const int row = ListView_GetNextItem(g.pathList, -1, LVNI_SELECTED);
		if (row < 0 || static_cast<size_t>(row) >= g.pathRows.size()) {
			return;
		}
		const auto [groupIndex, entryIndex] = g.pathRows[static_cast<size_t>(row)];
		const PathGroup& group = g.pathGroups[groupIndex];
		std::wstring text;
		text += L"装备：" + group.equipment + L"  目标：" + FormatActor(group.actorId, group.actorName) + L"\r\n";
		text += std::wstring(L"贴图类型：") + (entry->mapType == L"normal" ? L"Normal（法线）" : L"BaseColor") + L"\r\n";
		text += std::wstring(L"烘焙匹配当前任务：") + (entry->bakeFresh ? L"是" : L"否");
		if (!entry->bakeFresh && !entry->bakeFreshReason.empty()) {
			text += L"（" + entry->bakeFreshReason + L"）";
		}
		text += L"\r\n";
		if (!entry->sharedWithJob.empty()) {
			text += L"共享源贴图冲突：任务 " + entry->sharedWithJob;
			if (!entry->sharedWithTexture.empty()) {
				text += L" 的 " + entry->sharedWithTexture;
			}
			text += L"\r\n";
		}
		text += L"贴图（Data 引用）：" + entry->virtualPath + L"\r\n";
		if (entry->resolved) {
			text += L"游戏文件目录：" + fs::path(entry->resolvedPath).parent_path().wstring() + L"\r\n";
			text += L"游戏实际文件：" + entry->resolvedPath + L"\r\n";
		} else {
			text += L"游戏实际文件：（未找到）\r\n";
		}
		text += L"来源层：" + entry->provider + L"\r\n";
		text += L"替换状态：" + SwapStateDisplay(*entry) + L"\r\n";
		text += L"写入方式：" + std::wstring(entry->writeMode == L"overwrite" ? L"旧 overwrite" : L"实时（当前胜出源文件）") + L"\r\n";
		if (!entry->replaceTarget.empty()) {
			text += L"替换目标（实时写入）：" + entry->replaceTarget + L"\r\n";
		}
		if (!entry->markerFile.empty()) {
			text += L"标记文件：" + entry->markerFile + L"\r\n";
		}
		if (!entry->referenceCopy.empty()) {
			text += L"原图参考副本：" + entry->referenceCopy + L"\r\n";
		}
		if (!entry->originalSourcePath.empty()) {
			text += L"替换前来源：" + entry->originalSourcePath + L"\r\n";
		}
		if (!entry->replacedAt.empty()) {
			text += L"替换时间：" + entry->replacedAt + L"\r\n";
		}
		text += L"烘焙 DDS：" + entry->bakedDDS + L"\r\n";
		text += std::wstring(L"烘焙状态：") + (entry->bakedExists ? L"已生成" : L"尚未生成");
		SetWindowTextString(g.pathDetails, text);
	}

	bool CopyTextToClipboard(HWND a_owner, const std::wstring& a_text)
	{
		if (!OpenClipboard(a_owner)) {
			return false;
		}
		EmptyClipboard();
		const size_t bytes = (a_text.size() + 1) * sizeof(wchar_t);
		HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (!memory) {
			CloseClipboard();
			return false;
		}
		void* destination = GlobalLock(memory);
		if (!destination) {
			GlobalFree(memory);
			CloseClipboard();
			return false;
		}
		memcpy(destination, a_text.c_str(), bytes);
		GlobalUnlock(memory);
		SetClipboardData(CF_UNICODETEXT, memory);
		CloseClipboard();
		return true;
	}

	void OpenPathInExplorer(const std::wstring& a_path, HWND a_owner)
	{
		if (a_path.empty()) {
			return;
		}
		std::error_code ec;
		if (!fs::is_regular_file(a_path, ec)) {
			const std::wstring message = L"文件不存在：\n" + a_path;
			MessageBoxW(a_owner, message.c_str(), L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const std::wstring arguments = L"/select,\"" + a_path + L"\"";
		ShellExecuteW(a_owner, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
	}

	void RefreshPathWindowInfo()
	{
		std::vector<PathGroup> groups;
		std::wstring error;
		if (!BuildPathGroupsFromCli(groups, error)) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, error.c_str(), L"StockingBake", MB_ICONERROR | MB_OK);
			return;
		}
		g.pathGroups = std::move(groups);
		PopulatePathWindow();
	}

	std::optional<size_t> GetSelectedPathGroupIndex()
	{
		if (!g.pathList) {
			return std::nullopt;
		}
		const int row = ListView_GetNextItem(g.pathList, -1, LVNI_SELECTED);
		if (row < 0 || static_cast<size_t>(row) >= g.pathRows.size()) {
			return std::nullopt;
		}
		return g.pathRows[static_cast<size_t>(row)].first;
	}

	bool ConfirmPathAction(const std::wstring& a_text)
	{
		return MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, a_text.c_str(), L"StockingBake - 替换确认", MB_YESNO | MB_ICONQUESTION) == IDYES;
	}

	bool GetPathWindowContext(std::wstring& a_output, std::wstring& a_mo2)
	{
		a_output = GetWindowTextString(g.outputEdit);
		a_mo2 = GetWindowTextString(g.mo2Edit);
		if (a_output.empty()) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"输出目录为空。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return false;
		}
		if (a_mo2.empty()) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"MO2 根目录为空。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return false;
		}
		return true;
	}

	void RunPathWindowCliAction(const std::wstring& a_arguments, bool a_showSuccess)
	{
		if (g.busy) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"当前正在烘焙，请等待完成后再执行替换或恢复。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const HCURSOR previous = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
		const std::unique_ptr<BakeThreadResult> result = RunCliCapture(g.cliPath, a_arguments);
		RefreshPathWindowInfo();
		SetCursor(previous ? previous : LoadCursorW(nullptr, IDC_ARROW));
		if (!result) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"替换/恢复进程没有返回结果。", L"StockingBake", MB_ICONERROR | MB_OK);
			return;
		}
		if (result->ok && !a_showSuccess) {
			return;
		}
		std::wstring text = !result->error.empty() ? result->error : result->log;
		if (text.empty()) {
			text = result->ok ? L"操作完成。" : (L"操作失败（退出码 " + std::to_wstring(result->exitCode) + L"）。");
		}
		MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, text.c_str(), L"StockingBake", (result->ok ? MB_ICONINFORMATION : MB_ICONWARNING) | MB_OK);
	}

	void SwapSelectedPathGroup()
	{
		if (g.busy) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"当前正在烘焙，请等待完成后再执行替换。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const std::optional<size_t> groupIndex = GetSelectedPathGroupIndex();
		if (!groupIndex || *groupIndex >= g.pathGroups.size()) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"请先选择一行贴图，再替换其所属装备。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const PathGroup& group = g.pathGroups[*groupIndex];
		if (group.orphanBlocked) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd,
				L"该装备已从游戏删除；当前离线任务只能恢复替换，不能继续替换贴图。恢复后请刷新主窗口清理孤立任务。",
				L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		size_t replaceable = 0;
		for (const PathEntry& entry : group.textures) {
			if (entry.resolved && entry.bakedExists && entry.bakeFresh && entry.sharedWithJob.empty() && entry.writeMode != L"overwrite" &&
				(entry.swapState == L"unreplaced" || entry.swapState == L"replaced")) {
				++replaceable;
			}
		}
		if (replaceable == 0) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd,
				L"选中装备没有可实时写入的贴图：可能烘焙结果已过期、源贴图正被其他装备替换、存在冲突、尚未烘焙，或仍是旧 overwrite 标记。",
				L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		if (replaceable != group.textures.size()) {
			const std::wstring message = L"选中装备有 " + std::to_wstring(group.textures.size() - replaceable) + L" / " +
			                             std::to_wstring(group.textures.size()) +
			                             L" 张贴图当前不能替换（可能烘焙结果已过期、共享源贴图、未烘焙或存在冲突）。\n"
			                             L"为避免只替换一部分 BaseColor/Normal，整组装备都不会写入。请先刷新/重新烘焙，或处理冲突后再试。";
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, message.c_str(), L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		std::wstring output;
		std::wstring mo2;
		if (!GetPathWindowContext(output, mo2)) {
			return;
		}
		const std::wstring message = L"将把 " + FormatPathGroup(group) + L" 的 " + std::to_wstring(replaceable) +
		                             L" 张烘焙贴图实时写入当前胜出的原文件（通常是 mod 源文件）。\n"
		                             L"已有替换会直接更新内容，不改变文件路径；原图备份保存在 BakeOut\\<job>\\original。\n"
		                             L"替换后切换装备/重新加载贴图即可看到变化；冲突或校验不一致的文件会跳过。\n\n继续？";
		if (!ConfirmPathAction(message)) {
			return;
		}
		const std::wstring arguments = L"--out " + QuoteArg(output) + L" --mo2-root " + QuoteArg(mo2) + L" --job " + QuoteArg(group.jobFile) + L" --swap";
		RunPathWindowCliAction(arguments, true);
	}

	void RestoreSelectedPathGroup()
	{
		if (g.busy) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"当前正在烘焙，请等待完成后再执行恢复。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const std::optional<size_t> groupIndex = GetSelectedPathGroupIndex();
		if (!groupIndex || *groupIndex >= g.pathGroups.size()) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"请先选择一行贴图，再恢复其所属装备。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		const PathGroup& group = g.pathGroups[*groupIndex];
		std::wstring output;
		std::wstring mo2;
		if (!GetPathWindowContext(output, mo2)) {
			return;
		}
		const std::wstring arguments = L"--out " + QuoteArg(output) + L" --mo2-root " + QuoteArg(mo2) + L" --job " + QuoteArg(group.jobFile) + L" --restore";
		RunPathWindowCliAction(arguments, false);
	}

	void RestoreAllPathGroups()
	{
		if (g.busy) {
			MessageBoxW(g.pathWindow ? g.pathWindow : g.hwnd, L"当前正在烘焙，请等待完成后再执行恢复。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		std::wstring output;
		std::wstring mo2;
		if (!GetPathWindowContext(output, mo2)) {
			return;
		}
		const std::wstring arguments = L"--out " + QuoteArg(output) + L" --mo2-root " + QuoteArg(mo2) + L" --restore-all";
		RunPathWindowCliAction(arguments, false);
	}

	void OpenPathWindow()
	{
		if (g.pathWindow) {
			RefreshPathWindowInfo();
			ShowWindow(g.pathWindow, SW_SHOW);
			SetForegroundWindow(g.pathWindow);
			return;
		}
		if (g.jobs.empty()) {
			MessageBoxW(g.hwnd, L"当前目录没有可查看的装备任务。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
			return;
		}
		std::vector<PathGroup> groups;
		std::wstring error;
		if (!BuildPathGroupsFromCli(groups, error)) {
			MessageBoxW(g.hwnd, error.c_str(), L"StockingBake", MB_ICONERROR | MB_OK);
			return;
		}
		g.pathGroups = std::move(groups);

		const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
		RECT rect{ 0, 0, 1480, 690 };
		AdjustWindowRectEx(&rect, style, FALSE, 0);
		HWND pathWindow = CreateWindowExW(0, kPathWindowClass, L"游戏文件与替换 - StockingBake", style, CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left,
			rect.bottom - rect.top, g.hwnd, nullptr, g.instance, nullptr);
		if (!pathWindow) {
			MessageBoxW(g.hwnd, L"无法创建游戏文件与替换窗口。", L"StockingBake", MB_ICONERROR | MB_OK);
			return;
		}
		g.pathWindow = pathWindow;
		PopulatePathWindow();
		ShowWindow(pathWindow, SW_SHOW);
		UpdateWindow(pathWindow);
	}

	LRESULT CALLBACK PathWindowProc(HWND a_hwnd, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
	{
		switch (a_message) {
		case WM_CREATE:
			g.pathWindow = a_hwnd;
			g.pathSummary = CreateChildControl(a_hwnd, L"STATIC", L"", SS_LEFT, 0, IDC_PATH_SUMMARY, 12, 12, 1456, 22);
			g.pathList = CreateChildControl(a_hwnd, WC_LISTVIEW, L"",
				WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, WS_EX_CLIENTEDGE, IDC_PATH_LIST, 12, 40, 1456, 430);
			if (g.pathList) {
				ListView_SetExtendedListViewStyle(g.pathList, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
				ListView_EnableGroupView(g.pathList, TRUE);
				LVCOLUMNW column{};
				column.mask = LVCF_TEXT | LVCF_WIDTH;
				column.pszText = const_cast<LPWSTR>(L"贴图（游戏引用）");
				column.cx = 250;
				ListView_InsertColumn(g.pathList, 0, &column);
				column.pszText = const_cast<LPWSTR>(L"游戏实际文件");
				column.cx = 460;
				ListView_InsertColumn(g.pathList, 1, &column);
				column.pszText = const_cast<LPWSTR>(L"来源层");
				column.cx = 200;
				ListView_InsertColumn(g.pathList, 2, &column);
				column.pszText = const_cast<LPWSTR>(L"烘焙 DDS");
				column.cx = 430;
				ListView_InsertColumn(g.pathList, 3, &column);
				column.pszText = const_cast<LPWSTR>(L"状态");
				column.cx = 100;
				ListView_InsertColumn(g.pathList, 4, &column);
			}
			CreateChildControl(a_hwnd, L"STATIC", L"选中贴图详情：", SS_LEFT, 0, 0, 12, 478, 200, 18);
			g.pathDetails = CreateChildControl(a_hwnd, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
				WS_EX_CLIENTEDGE, IDC_PATH_DETAILS, 12, 498, 1456, 75);
			if (g.pathDetails) {
				SendMessageW(g.pathDetails, EM_SETLIMITTEXT, 0, 0);
			}
			g.pathStatus = CreateChildControl(a_hwnd, L"STATIC", L"", SS_LEFT, 0, IDC_PATH_STATUS, 12, 580, 1456, 22);
			g.pathRefresh = CreateChildControl(a_hwnd, L"BUTTON", L"刷新路径", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_REFRESH, 12, 610, 120, 30);
			g.pathCopyGame = CreateChildControl(a_hwnd, L"BUTTON", L"复制游戏路径", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_COPY_GAME, 144, 610, 150, 30);
			g.pathOpenGame = CreateChildControl(a_hwnd, L"BUTTON", L"打开游戏文件位置", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_OPEN_GAME, 306, 610, 170, 30);
			g.pathOpenBaked = CreateChildControl(a_hwnd, L"BUTTON", L"打开烘焙文件位置", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_OPEN_BAKED, 488, 610, 170, 30);
			CreateChildControl(a_hwnd, L"STATIC", L"替换/恢复：", SS_LEFT, 0, 0, 12, 653, 88, 18);
			g.pathSwap = CreateChildControl(a_hwnd, L"BUTTON", L"实时替换选中装备", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_SWAP, 104, 646, 180, 30);
			g.pathRestore = CreateChildControl(a_hwnd, L"BUTTON", L"恢复选中装备", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_RESTORE, 294, 646, 160, 30);
			g.pathRestoreAll = CreateChildControl(a_hwnd, L"BUTTON", L"恢复全部原图", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_PATH_RESTORE_ALL, 464, 646, 180, 30);
			return 0;

		case WM_COMMAND:
			switch (LOWORD(a_wParam)) {
			case IDC_PATH_REFRESH:
				RefreshPathWindowInfo();
				return 0;
			case IDC_PATH_COPY_GAME:
				{
					const PathEntry* entry = GetSelectedPathEntry();
					if (!entry || !entry->resolved || entry->resolvedPath.empty()) {
						MessageBoxW(a_hwnd, L"请选择一行已经解析到游戏文件的贴图。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
						return 0;
					}
					if (!CopyTextToClipboard(a_hwnd, entry->resolvedPath)) {
						MessageBoxW(a_hwnd, L"复制到剪贴板失败。", L"StockingBake", MB_ICONERROR | MB_OK);
					}
					return 0;
				}
			case IDC_PATH_OPEN_GAME:
				{
					const PathEntry* entry = GetSelectedPathEntry();
					if (!entry || !entry->resolved || entry->resolvedPath.empty()) {
						MessageBoxW(a_hwnd, L"请选择一行已经解析到游戏文件的贴图。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
						return 0;
					}
					OpenPathInExplorer(entry->resolvedPath, a_hwnd);
					return 0;
				}
			case IDC_PATH_OPEN_BAKED:
				{
					const PathEntry* entry = GetSelectedPathEntry();
					if (!entry || entry->bakedDDS.empty()) {
						MessageBoxW(a_hwnd, L"请选择一行贴图。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
						return 0;
					}
					OpenPathInExplorer(entry->bakedDDS, a_hwnd);
					return 0;
				}
			case IDC_PATH_SWAP:
				SwapSelectedPathGroup();
				return 0;
			case IDC_PATH_RESTORE:
				RestoreSelectedPathGroup();
				return 0;
			case IDC_PATH_RESTORE_ALL:
				RestoreAllPathGroups();
				return 0;
			default:
				break;
			}
			break;

		case WM_NOTIFY:
			if (a_lParam) {
				const auto* header = reinterpret_cast<NMHDR*>(a_lParam);
				if (header->idFrom == IDC_PATH_LIST && header->code == LVN_ITEMCHANGED) {
					UpdatePathDetails();
				}
			}
			break;

		case WM_CLOSE:
			DestroyWindow(a_hwnd);
			return 0;

		case WM_DESTROY:
			g.pathWindow = nullptr;
			g.pathList = nullptr;
			g.pathSummary = nullptr;
			g.pathStatus = nullptr;
			g.pathRefresh = nullptr;
			g.pathCopyGame = nullptr;
			g.pathOpenGame = nullptr;
			g.pathOpenBaked = nullptr;
			g.pathDetails = nullptr;
			g.pathSwap = nullptr;
			g.pathRestore = nullptr;
			g.pathRestoreAll = nullptr;
			g.pathRows.clear();
			return 0;

		default:
			break;
		}
		return DefWindowProcW(a_hwnd, a_message, a_wParam, a_lParam);
	}

	void CreateControls()
	{
		g.exportEdit = CreateChildWindow(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_EXPORT_EDIT, 104, 12, 756, 26);
		g.exportBrowse = CreateChildWindow(L"BUTTON", L"选择文件夹...", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_EXPORT_BROWSE, 872, 11, 144, 28);
		g.outputEdit = CreateChildWindow(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_OUTPUT_EDIT, 104, 44, 756, 26);
		g.outputBrowse = CreateChildWindow(L"BUTTON", L"选择文件夹...", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_OUTPUT_BROWSE, 872, 43, 144, 28);
		g.mo2Edit = CreateChildWindow(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, IDC_MO2_EDIT, 104, 76, 756, 26);
		g.mo2Browse = CreateChildWindow(L"BUTTON", L"选择文件夹...", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_MO2_BROWSE, 872, 75, 144, 28);

		CreateChildWindow(L"STATIC", L"导出目录：", SS_LEFT, 0, 0, 12, 16, 88, 22);
		CreateChildWindow(L"STATIC", L"输出目录：", SS_LEFT, 0, 0, 12, 48, 88, 22);
		CreateChildWindow(L"STATIC", L"MO2 根目录：", SS_LEFT, 0, 0, 12, 80, 88, 22);

		g.summary = CreateChildWindow(L"STATIC", L"当前目录：0 个装备，0 张贴图", SS_LEFT, 0, IDC_SUMMARY, 12, 116, 1008, 22);
		g.tree = CreateChildWindow(WC_TREEVIEW, L"", WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS,
			WS_EX_CLIENTEDGE, IDC_TREE, 12, 140, 1008, 420);

		g.bakeSelected = CreateChildWindow(L"BUTTON", L"烘焙选中", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_BAKE_SELECTED, 12, 574, 150, 32);
		g.bakeAll = CreateChildWindow(L"BUTTON", L"烘焙全部", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_BAKE_ALL, 174, 574, 140, 32);
		g.openOutput = CreateChildWindow(L"BUTTON", L"打开输出目录", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_OPEN_OUTPUT, 326, 574, 160, 32);
		g.viewPaths = CreateChildWindow(L"BUTTON", L"游戏文件与替换", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_VIEW_PATHS, 498, 574, 180, 32);
		g.refresh = CreateChildWindow(L"BUTTON", L"刷新", WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_REFRESH, 690, 574, 110, 32);

		g.status = CreateChildWindow(L"STATIC", L"", SS_LEFT, 0, IDC_STATUS, 12, 614, 1008, 22);
		CreateChildWindow(L"STATIC", L"日志：", SS_LEFT, 0, 0, 12, 642, 88, 20);
		g.log = CreateChildWindow(L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, WS_EX_CLIENTEDGE, IDC_LOG, 12, 664, 1008, 120);
		if (g.log) {
			SendMessageW(g.log, EM_SETLIMITTEXT, 0, 0);
		}
	}

	void CreateApplicationFont()
	{
		NONCLIENTMETRICSW metrics{};
		metrics.cbSize = sizeof(metrics);
		if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
			g.font = CreateFontIndirectW(&metrics.lfMessageFont);
		}
		if (!g.font) {
			g.font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
		}
	}

	void BrowseExportFolder()
	{
		std::wstring selected;
		if (!PickFolder(GetWindowTextString(g.exportEdit), selected)) {
			return;
		}
		SetWindowTextString(g.exportEdit, selected);
		SetWindowTextString(g.outputEdit, DefaultOutputForExport(selected));
		SaveSettings();
		ScanJobs();
	}

	void BrowseOutputFolder()
	{
		std::wstring selected;
		if (!PickFolder(GetWindowTextString(g.outputEdit), selected)) {
			return;
		}
		SetWindowTextString(g.outputEdit, selected);
		SaveSettings();
		UpdateControls();
	}

	void BrowseMo2Folder()
	{
		std::wstring selected;
		if (!PickFolder(GetWindowTextString(g.mo2Edit), selected)) {
			return;
		}
		SetWindowTextString(g.mo2Edit, selected);
		SaveSettings();
	}

	LRESULT CALLBACK WindowProc(HWND a_hwnd, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
	{
		switch (a_message) {
		case WM_CREATE:
			g.hwnd = a_hwnd;
			CreateApplicationFont();
			CreateControls();
			LoadSettings();
			ScanJobs();
			return 0;

		case WM_COMMAND:
			switch (LOWORD(a_wParam)) {
			case IDC_EXPORT_BROWSE:
				BrowseExportFolder();
				return 0;
			case IDC_OUTPUT_BROWSE:
				BrowseOutputFolder();
				return 0;
			case IDC_MO2_BROWSE:
				BrowseMo2Folder();
				return 0;
			case IDC_BAKE_SELECTED:
				BakeSelected();
				return 0;
			case IDC_BAKE_ALL:
				BakeAll();
				return 0;
			case IDC_OPEN_OUTPUT:
				OpenOutputFolder();
				return 0;
			case IDC_VIEW_PATHS:
				OpenPathWindow();
				return 0;
			case IDC_REFRESH:
				SaveSettings();
				ScanJobs();
				return 0;
			default:
				break;
			}
			break;

		case WM_NOTIFY:
			if (a_lParam && reinterpret_cast<NMHDR*>(a_lParam)->idFrom == IDC_TREE) {
				const auto code = reinterpret_cast<NMHDR*>(a_lParam)->code;
				if (code == TVN_SELCHANGEDW) {
					UpdateControls();
				}
			}
			break;

		case WM_BAKE_DONE:
			OnBakeComplete(a_lParam);
			return 0;

		case WM_CLOSE:
			if (g.busy) {
				MessageBoxW(a_hwnd, L"正在烘焙，请等当前烘焙完成后再关闭窗口。", L"StockingBake", MB_ICONINFORMATION | MB_OK);
				return 0;
			}
			SaveSettings();
			if (g.pathWindow) {
				DestroyWindow(g.pathWindow);
				g.pathWindow = nullptr;
			}
			DestroyWindow(a_hwnd);
			return 0;

		case WM_DESTROY:
			if (g.font) {
				DeleteObject(g.font);
				g.font = nullptr;
			}
			PostQuitMessage(0);
			return 0;

		default:
			break;
		}
		return DefWindowProcW(a_hwnd, a_message, a_wParam, a_lParam);
	}
}

int WINAPI wWinMain(HINSTANCE a_instance, HINSTANCE, PWSTR, int a_showCommand)
{
	g.instance = a_instance;

	HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	const bool shouldCoUninitialize = SUCCEEDED(comHr);

	INITCOMMONCONTROLSEX commonControls{};
	commonControls.dwSize = sizeof(commonControls);
	commonControls.dwICC = ICC_TREEVIEW_CLASSES | ICC_STANDARD_CLASSES;
	InitCommonControlsEx(&commonControls);

	const std::wstring exePath = GetExePath();
	const fs::path exeDir = fs::path(exePath).parent_path();
	g.cliPath = (exeDir / L"StockingBake.exe").wstring();
	g.commandLineMo2Root = ParseCommandLineMo2Root();
	g.detectedMo2Root = FindMo2RootNear(exeDir);
	if (g.detectedMo2Root.empty()) {
		std::error_code cwdEc;
		const fs::path cwd = fs::current_path(cwdEc);
		if (!cwdEc) {
			g.detectedMo2Root = FindMo2RootNear(cwd);
		}
	}
	g.configPath = UserConfigPath(exeDir);
	MigrateLegacyConfig(g.configPath, exeDir);

	WNDCLASSEXW windowClass{};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.style = CS_HREDRAW | CS_VREDRAW;
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = a_instance;
	windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
	windowClass.lpszClassName = kWindowClass;
	if (!RegisterClassExW(&windowClass)) {
		if (shouldCoUninitialize) {
			CoUninitialize();
		}
		return 1;
	}
	WNDCLASSEXW pathWindowClass = windowClass;
	pathWindowClass.lpfnWndProc = PathWindowProc;
	pathWindowClass.lpszClassName = kPathWindowClass;
	if (!RegisterClassExW(&pathWindowClass)) {
		if (shouldCoUninitialize) {
			CoUninitialize();
		}
		return 1;
	}

	const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
	RECT rect{ 0, 0, kClientWidth, kClientHeight };
	AdjustWindowRectEx(&rect, style, FALSE, 0);
	HWND hwnd = CreateWindowExW(0, kWindowClass, kWindowTitle, style, CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top,
		nullptr, nullptr, a_instance, nullptr);
	if (!hwnd) {
		if (shouldCoUninitialize) {
			CoUninitialize();
		}
		return 1;
	}

	ShowWindow(hwnd, a_showCommand);
	UpdateWindow(hwnd);

	MSG message{};
	while (GetMessageW(&message, nullptr, 0, 0) > 0) {
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}

	if (g.worker.joinable()) {
		g.worker.join();
	}
	if (shouldCoUninitialize) {
		CoUninitialize();
	}
	return static_cast<int>(message.wParam);
}
