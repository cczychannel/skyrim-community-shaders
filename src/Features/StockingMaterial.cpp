#include "StockingMaterial.h"

#include "Globals.h"
#include "Hooks.h"
#include "IconsTabler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Stocking/BSLightingShaderMaterialStocking.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

#define I18N_KEY_PREFIX "feature.stocking_material."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	StockingMaterial::Settings,
	selectedDefinition,
	selectedPreset,
	enabled,
	bakedShader)

namespace
{
	std::string NormalizeTexturePath(std::string a_path)
	{
		std::replace(a_path.begin(), a_path.end(), '/', '\\');
		std::transform(a_path.begin(), a_path.end(), a_path.begin(), [](unsigned char a_char) {
			return static_cast<char>(std::tolower(a_char));
		});
		return a_path;
	}

	std::string CanonicalTexturePath(std::string a_path)
	{
		a_path = NormalizeTexturePath(std::move(a_path));
		if (a_path.rfind("data\\", 0) == 0) {
			a_path.erase(0, 5);
		}
		return a_path;
	}

	// Body and hand skin maps are shared actor textures, not stocking materials.
	// Keep them out of target matching and Bake/job output.
	bool IsExcludedSkinTexture(std::string_view a_path)
	{
		const std::string path = NormalizeTexturePath(std::string(a_path));
		static constexpr const char* kExcludedTokens[] = {
			"\\bodychange\\",
			"\\femalebody",
			"\\femalehands",
			"\\femalehead",
			"\\malebody",
			"\\malehands",
			"\\malehead",
		};
		return std::any_of(std::begin(kExcludedTokens), std::end(kExcludedTokens), [&](const char* a_token) {
			return path.find(a_token) != std::string::npos;
		});
	}

	std::uint64_t Fnv1a64(const std::string& a_text)
	{
		std::uint64_t hash = 14695981039346656037ull;
		for (const unsigned char a_char : a_text) {
			hash ^= a_char;
			hash *= 1099511628211ull;
		}
		return hash;
	}

	std::string SanitizeFileComponent(std::string a_value, const std::string& a_fallback)
	{
		for (char& ch : a_value) {
			if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != ' ' && ch != '-' && ch != '_' && ch != '.') {
				ch = '_';
			}
		}
		if (a_value.empty()) {
			a_value = a_fallback;
		}
		if (a_value.size() > 64) {
			a_value.resize(64);
		}
		return a_value;
	}

	std::string TargetRootFromName(std::string a_name)
	{
		// Older target files did not store targetRoot. Their name is the scan subtree
		// label; strip the display-only suffixes before using it as the fallback root.
		for (const std::string_view suffix : { std::string_view(" (target)"), std::string_view(" (preview)") }) {
			if (a_name.size() >= suffix.size() &&
				a_name.compare(a_name.size() - suffix.size(), suffix.size(), suffix) == 0) {
				a_name.resize(a_name.size() - suffix.size());
				break;
			}
		}
		return a_name;
	}

	bool TargetRootMatches(const StockingDefinition& a_definition, const std::string& a_root)
	{
		if (a_root.empty()) {
			return false;
		}
		const std::string effectiveRoot = a_definition.targetRoot.empty() ? TargetRootFromName(a_definition.name) : a_definition.targetRoot;
		return !effectiveRoot.empty() && _stricmp(effectiveRoot.c_str(), a_root.c_str()) == 0;
	}

	struct GeometryLookupCache
	{
		std::uint32_t frame = UINT32_MAX;
		std::uint64_t epoch = 0;
		std::unordered_map<const RE::BSGeometry*, StockingMaterial::GeometryBinding> entries;
		std::unordered_map<const RE::NiAVObject*, std::uint32_t> actorRoots;
		bool actorRootsBuilt = false;
	};

	GeometryLookupCache& GetGeometryLookupCache()
	{
		// Per-thread so render hooks never contend with one another. The frame and
		// epoch pair makes explicit invalidation visible to every hook thread.
		static thread_local GeometryLookupCache cache;
		return cache;
	}

	void CopyDefinitionParameters(const StockingDefinition& a_source, StockingDefinition& a_target)
	{
		a_target.glossiness = a_source.glossiness;
		a_target.specularMult = a_source.specularMult;
		a_target.anisotropy = a_source.anisotropy;
		a_target.fineWeight = a_source.fineWeight;
		a_target.normalStrength = a_source.normalStrength;
		a_target.fiberRotation = a_source.fiberRotation;
		a_target.knitStrength = a_source.knitStrength;
		a_target.knitShading = a_source.knitShading;
		a_target.tintHue = a_source.tintHue;
		a_target.highlightHue = a_source.highlightHue;
		a_target.tintSaturation = a_source.tintSaturation;
		a_target.tintOverride = a_source.tintOverride;
		a_target.tintColorValue = a_source.tintColorValue;
		a_target.alphaDrivenTint = a_source.alphaDrivenTint;
		a_target.tintSpecularTint = a_source.tintSpecularTint;
		a_target.tintThickness = a_source.tintThickness;
		a_target.transparency = a_source.transparency;
		a_target.overallOpacity = a_source.overallOpacity;
		a_target.aoStrength = a_source.aoStrength;
		a_target.knitScale = a_source.knitScale;
		a_target.knitRotation = a_source.knitRotation;
		a_target.knitCustomPath = a_source.knitCustomPath;
		a_target.knitTargetStd = a_source.knitTargetStd;
		a_target.knitFlipY = a_source.knitFlipY;
	}

	void LoadPresetParameters(const json& config, StockingDefinition& def)
	{
		def.glossiness = config.value("glossiness", def.glossiness);
		def.specularMult = config.value("specularMult", def.specularMult);
		def.anisotropy = config.value("anisotropy", def.anisotropy);
		def.fineWeight = config.value("fineWeight", def.fineWeight);
		def.normalStrength = config.value("normalStrength", def.normalStrength);
		def.fiberRotation = config.value("fiberRotation", def.fiberRotation);
		def.knitStrength = config.value("knitStrength", def.knitStrength);
		def.knitShading = config.value("knitShading", def.knitShading);
		def.knitScale = config.value("knitScale", def.knitScale);
		def.knitRotation = config.value("knitRotation", def.knitRotation);
		def.knitCustomPath = config.value("knitCustomPath", def.knitCustomPath);
		def.knitTargetStd = config.value("knitTargetStd", def.knitTargetStd);
		def.knitFlipY = config.value("knitFlipY", def.knitFlipY);
		def.aoStrength = std::clamp(config.value("aoStrength", def.aoStrength), 0.0f, 1.0f);
		const bool hsb01 = config.value("hsb01", false);
		def.tintHue = config.value("tintHue", def.tintHue);
		if (!hsb01) {
			def.tintHue /= 360.0f;
		}
		def.tintHue -= std::floor(def.tintHue);
		def.highlightHue = std::clamp(config.value("highlightHue", def.tintHue), 0.0f, 1.0f);
		def.tintSaturation = std::clamp(config.value("tintSaturation", def.tintSaturation), 0.0f, 1.0f);
		def.tintOverride = config.value("tintOverride", def.tintOverride);
		def.alphaDrivenTint = std::clamp(config.value("alphaDrivenTint", def.alphaDrivenTint), 0.0f, 1.0f);
		if (config.contains("tintColorValue")) {
			def.tintColorValue = config.value("tintColorValue", def.tintColorValue);
		} else {
			def.tintColorValue = config.value("tintValue", def.tintColorValue);
		}
		def.tintColorValue = std::clamp(def.tintColorValue, 0.0f, 1.0f);
		def.tintSpecularTint = config.value("tintSpecularTint", def.tintSpecularTint);
		def.tintThickness = config.value("tintThickness", def.tintThickness);
		def.transparency = std::clamp(config.value("transparency", def.transparency), 0.0f, 1.0f);
		def.overallOpacity = std::clamp(config.value("overallOpacity", def.overallOpacity), 0.0f, 1.0f);
	}

	std::string WideToUtf8(const std::wstring& a_text)
	{
		if (a_text.empty()) {
			return {};
		}
		const int size = ::WideCharToMultiByte(CP_UTF8, 0, a_text.c_str(), static_cast<int>(a_text.size()), nullptr, 0, nullptr, nullptr);
		if (size <= 0) {
			return {};
		}
		std::string result(static_cast<std::size_t>(size), '\0');
		::WideCharToMultiByte(CP_UTF8, 0, a_text.c_str(), static_cast<int>(a_text.size()), result.data(), size, nullptr, nullptr);
		return result;
	}

	std::wstring Utf8ToWide(const std::string& a_text)
	{
		if (a_text.empty()) {
			return {};
		}
		const int size = ::MultiByteToWideChar(CP_UTF8, 0, a_text.c_str(), static_cast<int>(a_text.size()), nullptr, 0);
		if (size <= 0) {
			return {};
		}
		std::wstring result(static_cast<std::size_t>(size), L'\0');
		::MultiByteToWideChar(CP_UTF8, 0, a_text.c_str(), static_cast<int>(a_text.size()), result.data(), size);
		return result;
	}

	const std::filesystem::path kKnitCustomFolder = std::filesystem::path(L"Data") / L"Shaders" / L"Stocking" / L"Custom";

	// Set while the current render pass (same thread) draws the stocking material.
	thread_local bool g_stockingRenderPass = false;
	thread_local bool g_stockingBakedRenderPass = false;

	// Normal maps are frequently BC-compressed, sRGB or BGRA, so pick a conversion path per source.
	HRESULT CopyKnitPixelsToRgba8(const DirectX::ScratchImage& a_source, DirectX::ScratchImage& a_result)
	{
		const auto& meta = a_source.GetMetadata();
		const auto* src = a_source.GetImage(0, 0, 0);
		if (!src || !src->pixels) {
			return E_INVALIDARG;
		}

		HRESULT hr = a_result.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, meta.width, meta.height, 1, 1);
		if (FAILED(hr)) {
			return hr;
		}
		const auto* dst = a_result.GetImage(0, 0, 0);
		if (!dst || !dst->pixels) {
			return E_POINTER;
		}

		const bool bgra = meta.format == DXGI_FORMAT_B8G8R8A8_UNORM || meta.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
		                  meta.format == DXGI_FORMAT_B8G8R8X8_UNORM;
		const bool tenBit = meta.format == DXGI_FORMAT_R10G10B10A2_UNORM;
		if (!bgra && !tenBit && meta.format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && meta.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
			return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
		}

		for (std::size_t y = 0; y < meta.height; ++y) {
			const auto* srcRow = src->pixels + y * src->rowPitch;
			auto* dstRow = dst->pixels + y * dst->rowPitch;
			for (std::size_t x = 0; x < meta.width; ++x) {
				std::uint8_t r = 0, g = 0, b = 0, a = 255;
				if (tenBit) {
					const auto value = reinterpret_cast<const std::uint32_t*>(srcRow)[x];
					r = static_cast<std::uint8_t>(((value >> 0) & 0x3FF) >> 2);
					g = static_cast<std::uint8_t>(((value >> 10) & 0x3FF) >> 2);
					b = static_cast<std::uint8_t>(((value >> 20) & 0x3FF) >> 2);
					a = static_cast<std::uint8_t>(((value >> 30) & 0x3) * 85);
				} else {
					const auto* px = srcRow + x * 4;
					if (bgra) {
						b = px[0];
						g = px[1];
						r = px[2];
						a = px[3];
					} else {
						r = px[0];
						g = px[1];
						b = px[2];
						a = px[3];
					}
				}
				dstRow[x * 4 + 0] = r;
				dstRow[x * 4 + 1] = g;
				dstRow[x * 4 + 2] = b;
				dstRow[x * 4 + 3] = a;
			}
		}
		return S_OK;
	}

	// Reads any normal map into a plain R8G8B8A8_UNORM copy.
	HRESULT LoadKnitImageRgba8(const std::filesystem::path& a_path, DirectX::ScratchImage& a_source, DirectX::ScratchImage& a_result)
	{
		const bool isDds = _wcsicmp(a_path.extension().c_str(), L".dds") == 0;
		HRESULT hr = isDds ? DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, a_source) : DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, a_source);
		if (FAILED(hr)) {
			// Files are frequently mislabelled (.jpg that is really DDS and vice versa).
			DirectX::ScratchImage retry;
			const HRESULT hr2 = isDds ? DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, retry) : DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, retry);
			if (FAILED(hr2)) {
				logger::error("[StockingMaterial] normal map read failed for {} (dds=0x{:08X}, wic=0x{:08X})", a_path.string(),
					static_cast<std::uint32_t>(isDds ? hr : hr2), static_cast<std::uint32_t>(isDds ? hr2 : hr));
				return hr2;
			}
			a_source = std::move(retry);
		}

		const auto& meta = a_source.GetMetadata();
		const DXGI_FORMAT format = meta.format;

		if (DirectX::IsCompressed(format)) {
			hr = DirectX::Decompress(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM, a_result);
			if (FAILED(hr)) {
				logger::error("[StockingMaterial] normal map decompress failed 0x{:08X}", static_cast<std::uint32_t>(hr));
				return hr;
			}
			return S_OK;
		}

		hr = DirectX::Convert(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM,
			DirectX::TEX_FILTER_DEFAULT, 0, a_result);
		if (SUCCEEDED(hr)) {
			return S_OK;
		}
		// sRGB sources (JPEG / many PNGs) need the explicit conversion flags.
		hr = DirectX::Convert(a_source.GetImages(), a_source.GetImageCount(), meta, DXGI_FORMAT_R8G8B8A8_UNORM,
			static_cast<DirectX::TEX_FILTER_FLAGS>(DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_SRGB_IN | DirectX::TEX_FILTER_SRGB_OUT),
			0, a_result);
		if (SUCCEEDED(hr)) {
			return S_OK;
		}

		// Last resort: swizzle the 32-bit layouts by hand (a normal map needs no gamma maths).
		hr = CopyKnitPixelsToRgba8(a_source, a_result);
		if (FAILED(hr)) {
			logger::error("[StockingMaterial] unsupported normal map format {} for {}", static_cast<int>(format), a_path.string());
		}
		return hr;
	}

	// Dominant period (in texels) of a normal map, from the autocorrelation of its column-averaged profile.
	float EstimateKnitPeriod(const std::uint8_t* a_pixels, std::size_t a_width, std::size_t a_height, std::size_t a_rowPitch, std::size_t a_channel)
	{
		if (!a_pixels || a_width < 8 || a_height < 4) {
			return 0.0f;
		}

		std::vector<float> profile(a_width, 0.0f);
		for (std::size_t y = 0; y < a_height; ++y) {
			const std::uint8_t* row = a_pixels + y * a_rowPitch;
			for (std::size_t x = 0; x < a_width; ++x) {
				profile[x] += static_cast<float>(row[x * 4 + a_channel]);
			}
		}

		float mean = 0.0f;
		for (auto& value : profile) {
			value /= static_cast<float>(a_height);
			mean += value;
		}
		mean /= static_cast<float>(profile.size());
		for (auto& value : profile) {
			value -= mean;
		}

		double energy = 0.0;
		for (float value : profile) {
			energy += static_cast<double>(value) * value;
		}
		if (energy <= 1e-6) {
			return 0.0f;
		}

		const std::size_t maxLag = a_width / 2;
		float bestLag = 0.0f;
		double bestScore = 0.0;
		for (std::size_t lag = 2; lag < maxLag; ++lag) {
			double sum = 0.0;
			for (std::size_t x = 0; x + lag < a_width; ++x) {
				sum += static_cast<double>(profile[x]) * profile[x + lag];
			}
			const double score = sum / energy;
			if (score > bestScore) {
				bestScore = score;
				bestLag = static_cast<float>(lag);
			}
		}
		return bestScore > 0.25 ? bestLag : 0.0f;
	}

	/**
	 * @brief Per-material setup for stocking materials, replacing the vanilla implementation.
	 *
	 * Vanilla SetupMaterial casts the material by its NIF feature (envmap, parallax, ...) and reads
	 * fields of that feature's concrete material class. The stocking material is a plain
	 * BSLightingShaderMaterialBase subclass and its pass uses the stock lighting technique, so
	 * only the base inputs are set here.
	 */
	void SetupStockingMaterialConstants(RE::BSLightingShader* a_shader, const RE::BSLightingShaderMaterialBase* a_material)
	{
		auto* shadowState = globals::game::shadowState;
		auto* smState = globals::game::smState;
		const auto& lightingPSConstants = ShaderConstants::LightingPS::Get();

		RE::BSGraphics::Renderer::PrepareVSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::PreparePSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);

		if (a_material->diffuseTexture) {
			shadowState->SetPSTexture(0, a_material->diffuseTexture->rendererTexture);
			shadowState->SetPSTextureAddressMode(0, static_cast<RE::BSGraphics::TextureAddressMode>(a_material->textureClampMode));
			shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		}
		if (a_material->normalTexture) {
			shadowState->SetPSTexture(1, a_material->normalTexture->rendererTexture);
			shadowState->SetPSTextureAddressMode(1, static_cast<RE::BSGraphics::TextureAddressMode>(a_material->textureClampMode));
			shadowState->SetPSTextureFilterMode(1, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		}

		{
			const std::uint32_t bufferIndex = smState->textureTransformCurrentBuffer;
			const std::array<float, 4> texCoordOffsetScale{
				a_material->texCoordOffset[bufferIndex].x,
				a_material->texCoordOffset[bufferIndex].y,
				a_material->texCoordScale[bufferIndex].x,
				a_material->texCoordScale[bufferIndex].y
			};
			shadowState->SetVSConstant(texCoordOffsetScale, RE::BSGraphics::ConstantGroupLevel::PerMaterial, 11);
		}

		const auto lightingFlags = a_shader->currentRawTechnique & ~(~0u << 24);
		if (lightingFlags & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::CharacterLight)) {
			std::array<float, 4> characterLightParams{};
			if (smState->characterLightEnabled) {
				std::copy_n(smState->characterLightParams, 4, characterLightParams.data());
			}
			shadowState->SetPSConstant(characterLightParams, RE::BSGraphics::ConstantGroupLevel::PerMaterial, lightingPSConstants.CharacterLightParams);
		}

		RE::BSGraphics::Renderer::FlushVSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::FlushPSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::ApplyVSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
		RE::BSGraphics::Renderer::ApplyPSConstantGroup(RE::BSGraphics::ConstantGroupLevel::PerMaterial);
	}

	struct BSStockingProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_renderFlags, RE::BSShaderAccumulator* a_accumulator)
		{
			auto renderPasses = func(a_property, a_geometry, a_renderFlags, a_accumulator);
			if (!renderPasses) {
				return renderPasses;
			}

			auto& feature = globals::features::stockingMaterial;
			if (!feature.loaded || !feature.settings.enabled) {
				return renderPasses;
			}

			if (feature.shaderHijackTest.load(std::memory_order_relaxed)) {
				auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);
				const bool alreadyStocking = IsStockingMaterial(a_property->material);
				if (!alreadyStocking && !feature.IsShaderHijackMaterial(base, a_geometry)) {
					return renderPasses;
				}
				if (!alreadyStocking && feature.hijackLogged.insert(base).second) {
					const bool isPbr = IsMaterialOfType<BSLightingShaderMaterialPBR>(base);
					const auto* def = feature.FindDefinitionForGeometry(a_geometry, base);
					logger::info("[StockingMaterial] hijack-test matched '{}': {} material (feature {}, diffuse '{}')",
						def ? def->name : std::string("<unknown>"),
						isPbr ? "PBR" : "native",
						static_cast<int>(base ? base->GetFeature() : RE::BSShaderMaterial::Feature::kDefault),
						base && base->diffuseTexture ? base->diffuseTexture->name.c_str() : "");
				}
			} else {
				feature.EnsureStockingMaterial(a_property);
				if (!IsStockingMaterial(a_property->material)) {
					return renderPasses;
				}
			}

			for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
				if (!pass->shader || pass->shader->shaderType != RE::BSShader::Type::Lighting) {
					continue;
				}

				const auto technique = pass->passEnum - SIE::ShaderCache::LightingTechniqueStart;
				auto flags = technique & ~(~0u << 24);
				// The engine drops unknown lighting techniques, and it derives the vertex/pixel
				// descriptors without bits 6-8. Keep the stock technique here; CS injects the
				// stocking flag into the descriptors right before the shader lookup.
				const auto type = SIE::ShaderCache::LightingShaderTechniques::None;

				flags &= ~(static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr) |
						   static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Deferred) |
						   static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Specular));

				pass->passEnum = ((static_cast<std::uint32_t>(type) << 24) | flags) + SIE::ShaderCache::LightingTechniqueStart;
			}

			return renderPasses;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	std::array<float, 32> MakeStockingParams(const StockingDefinition& a_definition, bool a_bakePreviewEnabled)
	{
		return {
			a_definition.glossiness, a_definition.specularMult, a_definition.anisotropy, a_definition.fineWeight,
			a_definition.normalStrength, a_definition.fiberRotation, a_definition.knitStrength, a_definition.knitShading,
			a_definition.tintHue, a_definition.tintSaturation, a_definition.tintOverride, a_definition.alphaDrivenTint,
			0.0f, 0.0f, a_definition.tintSpecularTint, a_definition.tintThickness,
			a_definition.aoStrength, a_definition.tintColorValue, 0.0f, a_definition.transparency,
			a_definition.knitScale, a_definition.knitRotation, a_definition.overallOpacity, 0.0f,
			a_definition.highlightHue, a_bakePreviewEnabled ? 1.0f : 0.0f, 0.0f, 0.0f,
			0.0f, 0.0f, 0.0f, 0.0f
		};
	}

	void AddStockingParameters(json& a_json, const StockingDefinition& a_definition)
	{
		a_json["glossiness"] = a_definition.glossiness;
		a_json["specularMult"] = a_definition.specularMult;
		a_json["anisotropy"] = a_definition.anisotropy;
		a_json["fineWeight"] = a_definition.fineWeight;
		a_json["normalStrength"] = a_definition.normalStrength;
		a_json["fiberRotation"] = a_definition.fiberRotation;
		a_json["knitStrength"] = a_definition.knitStrength;
		a_json["knitShading"] = a_definition.knitShading;
		a_json["knitScale"] = a_definition.knitScale;
		a_json["knitRotation"] = a_definition.knitRotation;
		a_json["knitCustomPath"] = a_definition.knitCustomPath;
		a_json["knitTargetStd"] = a_definition.knitTargetStd;
		a_json["knitFlipY"] = a_definition.knitFlipY;
		a_json["aoStrength"] = std::clamp(a_definition.aoStrength, 0.0f, 1.0f);
		a_json["hsb01"] = true;
		a_json["tintHue"] = a_definition.tintHue;
		a_json["highlightHue"] = std::clamp(a_definition.highlightHue, 0.0f, 1.0f);
		a_json["tintSaturation"] = std::clamp(a_definition.tintSaturation, 0.0f, 1.0f);
		a_json["tintOverride"] = a_definition.tintOverride;
		a_json["alphaDrivenTint"] = std::clamp(a_definition.alphaDrivenTint, 0.0f, 1.0f);
		a_json["tintColorValue"] = std::clamp(a_definition.tintColorValue, 0.0f, 1.0f);
		a_json["tintSpecularTint"] = a_definition.tintSpecularTint;
		a_json["tintThickness"] = a_definition.tintThickness;
		a_json["transparency"] = std::clamp(a_definition.transparency, 0.0f, 1.0f);
		a_json["overallOpacity"] = std::clamp(a_definition.overallOpacity, 0.0f, 1.0f);
	}

	void CollectScanMaterials(RE::NiAVObject* a_object, StockingMaterial::ScanEntry& a_entry)
	{
		if (!a_object) {
			return;
		}

		if (auto* geometry = netimmerse_cast<RE::BSGeometry*>(a_object)) {
			++a_entry.meshCount;
			if (auto* property = geometry->lightingShaderProp_cast()) {
				if (auto* base = property->material; base && base->GetType() == RE::BSShaderMaterial::Type::kLighting) {
					auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(base);
					if (material->diffuseTexture) {
						const char* name = material->diffuseTexture->name.c_str();
						if (name && *name && !IsExcludedSkinTexture(name)) {
							const bool seen = std::any_of(a_entry.textures.begin(), a_entry.textures.end(), [name](const std::string& a_existing) {
								return _stricmp(a_existing.c_str(), name) == 0;
							});
							if (!seen) {
								a_entry.textures.emplace_back(name);
							}
						}
					}
					if (material->diffuseTexture && material->normalTexture) {
						const char* diffuseName = material->diffuseTexture->name.c_str();
						const char* normalName = material->normalTexture->name.c_str();
						if (diffuseName && *diffuseName && normalName && *normalName && !IsExcludedSkinTexture(diffuseName)) {
							std::string normalized = CanonicalTexturePath(normalName);
							const bool seen = std::any_of(a_entry.normalTextures.begin(), a_entry.normalTextures.end(),
								[&normalized](const std::string& a_existing) {
									return _stricmp(a_existing.c_str(), normalized.c_str()) == 0;
								});
							if (!seen) {
								a_entry.normalTextures.emplace_back(std::move(normalized));
							}
						}
					}
				}
			}
		}

		if (auto* node = a_object->AsNode()) {
			for (const auto& child : node->GetChildren()) {
				CollectScanMaterials(child.get(), a_entry);
			}
		}
	}

	void CollectNormalTextureMap(RE::NiAVObject* a_object, std::unordered_map<std::string, std::string>& a_normals)
	{
		if (!a_object) {
			return;
		}

		if (auto* geometry = netimmerse_cast<RE::BSGeometry*>(a_object)) {
			if (auto* property = geometry->lightingShaderProp_cast()) {
				if (auto* base = property->material; base && base->GetType() == RE::BSShaderMaterial::Type::kLighting) {
					auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(base);
					if (material->diffuseTexture && material->normalTexture) {
						const char* diffuseName = material->diffuseTexture->name.c_str();
						const char* normalName = material->normalTexture->name.c_str();
						if (diffuseName && *diffuseName && normalName && *normalName && !IsExcludedSkinTexture(diffuseName)) {
							const std::string diffuse = CanonicalTexturePath(diffuseName);
							const std::string normal = CanonicalTexturePath(normalName);
							if (!diffuse.empty() && !normal.empty()) {
								a_normals.try_emplace(diffuse, normal);
							}
						}
					}
				}
			}
		}

		if (auto* node = a_object->AsNode()) {
			for (const auto& child : node->GetChildren()) {
				CollectNormalTextureMap(child.get(), a_normals);
			}
		}
	}

	void InvalidateRenderPassesForTree(RE::NiAVObject* a_root)
	{
		auto* root = a_root;
		if (!root) {
			return;
		}
		std::vector<RE::NiAVObject*> pending{ root };
		while (!pending.empty()) {
			auto* object = pending.back();
			pending.pop_back();
			if (!object) {
				continue;
			}
			if (auto* geometry = netimmerse_cast<RE::BSGeometry*>(object)) {
				if (auto* property = geometry->lightingShaderProp_cast()) {
					property->DoClearRenderPasses();
				}
			}
			if (auto* node = object->AsNode()) {
				for (const auto& child : node->GetChildren()) {
					pending.push_back(child.get());
				}
			}
		}
	}

	void InvalidatePlayerRenderPassesImpl()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		InvalidateRenderPassesForTree(player ? player->Get3D() : nullptr);
	}

	/** @brief Clear cached pass lists for the player and every loaded actor. */
	void InvalidateAllRenderPassesImpl()
	{
		InvalidatePlayerRenderPassesImpl();
		auto* processLists = RE::ProcessLists::GetSingleton();
		if (!processLists) {
			return;
		}
		auto clear = [](auto&& a_actor) {
			if (a_actor) {
				InvalidateRenderPassesForTree(a_actor->Get3D());
			}
		};
		for (auto& handle : processLists->highActorHandles) {
			clear(handle.get());
		}
		for (auto& handle : processLists->lowActorHandles) {
			clear(handle.get());
		}
		for (auto& handle : processLists->middleHighActorHandles) {
			clear(handle.get());
		}
		for (auto& handle : processLists->middleLowActorHandles) {
			clear(handle.get());
		}
	}

	struct BSStockingShader_SetupGeometry
	{
		static void thunk(RE::BSLightingShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_renderFlags)
		{
			auto& feature = globals::features::stockingMaterial;
			if (feature.loaded && feature.settings.enabled && a_pass && a_pass->shaderProperty) {
				if (auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(a_pass->shaderProperty);
					property && property->material) {
					auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
					if (IsStockingMaterial(property->material) || feature.IsShaderHijackMaterial(base, a_pass->geometry)) {
						const auto* params = feature.FindParamSourceForGeometry(a_pass->geometry, base);
						if (params) {
							if (params->dataTexture) {
								ID3D11ShaderResourceView* srv = params->dataTexture->srv.get();
								globals::d3d::context->PSSetShaderResources(104, 1, &srv);
							}

							if (!feature.IsBakedShaderForGeometry(a_pass->geometry, base)) {
								const Texture2D* knit = params->knitCustom ? params->knitCustom.get() : feature.knitNeutral.get();
								if (knit) {
									ID3D11ShaderResourceView* knitSrv = knit->srv.get();
									globals::d3d::context->PSSetShaderResources(107, 1, &knitSrv);
								}
							}
						}
					}
				}
			}
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct BSStockingShader_SetupMaterial
	{
		static void thunk(RE::BSLightingShader* a_shader, RE::BSLightingShaderMaterialBase const* a_material)
		{
			auto& feature = globals::features::stockingMaterial;
			if (feature.settings.enabled && a_material && (StockingMaterial::IsStockingRenderPassActive() || IsStockingMaterial(a_material) || feature.IsShaderHijackMaterial(a_material))) {
				SetupStockingMaterialConstants(a_shader, a_material);
				return;
			}
			func(a_shader, a_material);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// v2.0.6 has no core RenderPassImmediately hook, so stocking installs its own pass bracket.
	template <int N>
	struct BSBatchRenderer_RenderPassImmediately
	{
		static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
		{
			auto& stockingMaterial = globals::features::stockingMaterial;
			stockingMaterial.BeginRenderPass(a_pass);
			func(a_pass, a_technique, a_alphaTest, a_renderFlags);
			stockingMaterial.EndRenderPass();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// AE inlines the persistent pass loop. Only hook an unambiguous draw.
	std::uintptr_t FindPersistentPassListDrawCall()
	{
		constexpr std::size_t scanBytes = 0x200;
		constexpr std::size_t callSize = 5;
		const auto function = REL::RelocationID(100840, 107630).address();
		const auto target = REL::RelocationID(100854, 107644).address();

		std::uintptr_t found = 0;
		for (auto site = function; site + callSize <= function + scanBytes; ++site) {
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8)
				continue;
			if (site + callSize + *reinterpret_cast<const std::int32_t*>(site + 1) != target)
				continue;
			if (found)
				return 0;
			found = site;
		}
		return found;
	}

	void InstallRenderPassHooks()
	{
		logger::info("[StockingMaterial] Hooking BSBatchRenderer::RenderPassImmediately");
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<1>>(REL::RelocationID(100877, 107673).address() + REL::Relocate(0x1E5, 0x1EE));
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<2>>(REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<3>>(REL::RelocationID(100871, 107667).address() + REL::Relocate(0xEE, 0xED));
		if (REL::Module::IsAE()) {
			if (const auto persistentPassCall = FindPersistentPassListDrawCall(); persistentPassCall && SKSE::GetTrampoline().free_size() >= 14)
				stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately<4>>(persistentPassCall);
			else
				logger::warn("[StockingMaterial] Persistent pass list hook not installed");
		}
	}
}

void StockingMaterial::BeginRenderPass(const RE::BSRenderPass* a_pass)
{
	g_stockingRenderPass = false;
	g_stockingBakedRenderPass = false;
	if (!a_pass || !a_pass->shader || !a_pass->shaderProperty) {
		return;
	}
	if (a_pass->shader->shaderType.get() != RE::BSShader::Type::Lighting) {
		return;
	}
	auto* property = static_cast<RE::BSLightingShaderProperty*>(a_pass->shaderProperty);
	if (property->material) {
		auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
		auto& feature = globals::features::stockingMaterial;
		if (feature.settings.enabled && (IsStockingMaterial(property->material) || feature.IsShaderHijackMaterial(base, a_pass->geometry))) {
			g_stockingRenderPass = true;
			if (feature.IsBakedShaderForGeometry(a_pass->geometry, base)) {
				g_stockingBakedRenderPass = true;
			}
		}
	}
}

void StockingMaterial::EndRenderPass()
{
	g_stockingRenderPass = false;
	g_stockingBakedRenderPass = false;
}

bool StockingMaterial::IsStockingRenderPassActive()
{
	return g_stockingRenderPass;
}

bool StockingMaterial::IsStockingBakedRenderPassActive()
{
	return g_stockingBakedRenderPass;
}

bool StockingMaterial::LoadCustomKnit(StockingDefinition& a_definition) const
{
	auto* device = globals::d3d::device;
	if (!device) {
		return false;
	}
	if (a_definition.knitCustomPath.empty()) {
		return false;
	}

	DirectX::ScratchImage source;
	DirectX::ScratchImage rgba;
	const std::filesystem::path path(Utf8ToWide(a_definition.knitCustomPath));

	HRESULT hr = LoadKnitImageRgba8(path, source, rgba);
	if (FAILED(hr)) {
		logger::error("[StockingMaterial] custom knit '{}' read/convert failed (0x{:08X})", a_definition.knitCustomPath, static_cast<std::uint32_t>(hr));
		return false;
	}

	const auto* image = rgba.GetImage(0, 0, 0);
	if (!image || !image->pixels || image->width < 4 || image->height < 4) {
		logger::warn("[StockingMaterial] custom knit '{}' has no usable image data", a_definition.knitCustomPath);
		return false;
	}
	auto* pixels = image->pixels;
	const std::size_t width = image->width;
	const std::size_t height = image->height;
	const std::size_t pitch = image->rowPitch;

	// Measure current strength (xy treated as [-1,1]).
	double sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumYY = 0.0;
	const std::size_t count = width * height;
	for (std::size_t y = 0; y < height; ++y) {
		const std::uint8_t* row = pixels + y * pitch;
		for (std::size_t x = 0; x < width; ++x) {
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
	const double gain = std::clamp(static_cast<double>(a_definition.knitTargetStd) / measuredStd, 0.05, 20.0);

	// Normalise the amplitude, optional Y flip, rebuild Z.
	for (std::size_t y = 0; y < height; ++y) {
		std::uint8_t* row = pixels + y * pitch;
		for (std::size_t x = 0; x < width; ++x) {
			double nx = (static_cast<double>(row[x * 4 + 0]) / 255.0) * 2.0 - 1.0;
			double ny = (static_cast<double>(row[x * 4 + 1]) / 255.0) * 2.0 - 1.0;
			nx *= gain;
			ny = (a_definition.knitFlipY ? -ny : ny) * gain;
			const double xy2 = std::min(nx * nx + ny * ny, 0.999);
			const double nz = std::sqrt(1.0 - xy2);
			row[x * 4 + 0] = static_cast<std::uint8_t>(std::clamp(nx * 0.5 + 0.5, 0.0, 1.0) * 255.0 + 0.5);
			row[x * 4 + 1] = static_cast<std::uint8_t>(std::clamp(ny * 0.5 + 0.5, 0.0, 1.0) * 255.0 + 0.5);
			row[x * 4 + 2] = static_cast<std::uint8_t>(std::clamp(nz * 0.5 + 0.5, 0.0, 1.0) * 255.0 + 0.5);
			row[x * 4 + 3] = 255;
		}
	}

	// Bake the weave AO mask from the processed normal's concavity into the unused alpha
	// channel. The negative divergence of tangent-space XY is positive in pits/creases.
	{
		std::vector<float> curvature(count, 0.0f);
		double sumSq = 0.0;
		auto readNx = [&](std::size_t x, std::size_t y) {
			const std::uint8_t* r = pixels + y * pitch;
			return static_cast<float>(r[x * 4 + 0]) / 255.0f * 2.0f - 1.0f;
		};
		auto readNy = [&](std::size_t x, std::size_t y) {
			const std::uint8_t* r = pixels + y * pitch;
			return static_cast<float>(r[x * 4 + 1]) / 255.0f * 2.0f - 1.0f;
		};
		for (std::size_t y = 0; y < height; ++y) {
			const std::size_t yPrev = (y + height - 1) % height;
			const std::size_t yNext = (y + 1) % height;
			for (std::size_t x = 0; x < width; ++x) {
				const std::size_t xPrev = (x + width - 1) % width;
				const std::size_t xNext = (x + 1) % width;
				const float curv = -0.5f * ((readNx(xNext, y) - readNx(xPrev, y)) + (readNy(x, yNext) - readNy(x, yPrev)));
				curvature[y * width + x] = curv;
				sumSq += static_cast<double>(curv) * static_cast<double>(curv);
			}
		}
		const double rms = std::sqrt(sumSq / static_cast<double>(count));
		// Keep some dependence on the processed normal strength, then normalise the shape.
		const double amplitude = std::clamp(static_cast<double>(a_definition.knitTargetStd) / 0.25, 0.25, 1.5);
		for (std::size_t y = 0; y < height; ++y) {
			std::uint8_t* row = pixels + y * pitch;
			for (std::size_t x = 0; x < width; ++x) {
				const float curv = curvature[y * width + x];
				const float ao = rms > 1e-8 ? static_cast<float>(std::clamp(static_cast<double>(curv) / (rms * 1.5) * amplitude, 0.0, 1.0)) : 0.0f;
				row[x * 4 + 3] = static_cast<std::uint8_t>(ao * 255.0f + 0.5f);
			}
		}
	}

	// Measure the dominant period on the normalised data.
	a_definition.knitPeriodTexels = EstimateKnitPeriod(pixels, width, height, pitch, 0);
	a_definition.knitTextureWidth = static_cast<std::uint32_t>(width);

	DirectX::ScratchImage mipChain;
	hr = DirectX::GenerateMipMaps(rgba.GetImages(), rgba.GetImageCount(), rgba.GetMetadata(), DirectX::TEX_FILTER_DEFAULT, 0, mipChain);
	if (FAILED(hr)) {
		logger::error("[StockingMaterial] custom knit '{}' mip generation failed (0x{:08X})", a_definition.knitCustomPath, static_cast<std::uint32_t>(hr));
		return false;
	}

	ID3D11Resource* resource = nullptr;
	hr = DirectX::CreateTexture(device, mipChain.GetImages(), mipChain.GetImageCount(), mipChain.GetMetadata(), &resource);
	if (FAILED(hr) || !resource) {
		logger::error("[StockingMaterial] custom knit '{}' texture creation failed (0x{:08X})", a_definition.knitCustomPath, static_cast<std::uint32_t>(hr));
		return false;
	}

	auto texture = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(resource), "StockingMaterial::KnitCustom");
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = texture->desc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MostDetailedMip = 0;
	srvDesc.Texture2D.MipLevels = static_cast<UINT>(-1);
	texture->CreateSRV(srvDesc);
	a_definition.knitCustom = std::move(texture);

	logger::info("[StockingMaterial] custom knit '{}' {}x{} | strength {:.3f} -> {:.3f} (x{:.2f}) | period {} texels",
		a_definition.knitCustomPath, width, height, measuredStd, a_definition.knitTargetStd, gain, a_definition.knitPeriodTexels);
	return true;
}

void StockingMaterial::RefreshCustomNormals()
{
	customNormals.clear();
	customNormalsScanned = true;

	std::error_code ec;
	std::filesystem::create_directories(kKnitCustomFolder, ec);
	std::filesystem::directory_iterator it(kKnitCustomFolder, std::filesystem::directory_options::skip_permission_denied, ec);
	if (ec) {
		logger::warn("[StockingMaterial] cannot open Data/Shaders/Stocking/Custom");
		return;
	}
	for (const auto& entry : it) {
		std::error_code entryEc;
		if (!entry.is_regular_file(entryEc)) {
			continue;
		}
		std::wstring extension = entry.path().extension().wstring();
		std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t a_char) {
			return static_cast<wchar_t>(::towlower(a_char));
		});
		if (extension != L".dds" && extension != L".png" && extension != L".jpg" && extension != L".jpeg") {
			continue;
		}
		customNormals.push_back(WideToUtf8(entry.path().filename().wstring()));
	}
	std::sort(customNormals.begin(), customNormals.end());
}

void StockingMaterial::SetupResources()
{
	// Built-in test weaves were removed; only per-definition custom weave normals remain.
	// A 1x1 neutral normal keeps t107 defined when a definition has no custom weave.
	knitNeutral.reset();
	if (auto* device = globals::d3d::device) {
		const std::uint8_t pixel[4] = { 128, 128, 255, 0 };  // alpha = AO mask (0 = no occlusion)
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = 1;
		desc.Height = 1;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc = { 1, 0 };
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA data{};
		data.pSysMem = pixel;
		data.SysMemPitch = sizeof(pixel);
		ID3D11Texture2D* texture = nullptr;
		if (SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture))) {
			auto wrapped = eastl::make_unique<Texture2D>(texture, "StockingMaterial::NeutralKnit");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = desc.Format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MostDetailedMip = 0;
			srv.Texture2D.MipLevels = 1;
			wrapped->CreateSRV(srv);
			knitNeutral = std::move(wrapped);
		} else {
			logger::error("[StockingMaterial] failed to create neutral knit texture");
		}
	}
	ReloadDefinitions();
	RefreshCustomNormals();
}

void StockingMaterial::PostPostLoad()
{
	stl::write_vfunc<0x2A, BSStockingProperty_GetRenderPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x6, BSStockingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x4, BSStockingShader_SetupMaterial>(RE::VTABLE_BSLightingShader[0]);
	InstallRenderPassHooks();
	logger::info("[StockingMaterial] hooks installed");
}

void StockingMaterial::Reset()
{
	if (!loaded) {
		return;
	}
	// Capture the console's selected actor while it is live. If the game clears
	// the selection when the console closes, Scan can still use this last valid
	// actor reference until another actor is selected.
	const auto selectedRef = RE::Console::GetSelectedRef();
	if (const auto* actor = selectedRef ? selectedRef->As<RE::Actor>() : nullptr) {
		capturedConsoleActorFormID.store(actor->GetFormID(), std::memory_order_relaxed);
	}
}

void StockingMaterial::LoadSettings(json& o_json)
{
	settings = o_json;
	if (!o_json.contains("enabled") && o_json.contains("previewMode")) {
		settings.enabled = o_json.value("previewMode", true);
	}
	if (!presets.empty()) {
		settings.selectedPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
	}
	if (!definitions.empty()) {
		settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
		RebuildDataTextures();
	}
	if (settings.bakedShader) {
		if (!definitions.empty()) {
			LoadBakedSnapshots();
		}
	} else {
		ClearBakedSnapshots();
	}
	InvalidateGeometryLookupCache();
}

void StockingMaterial::SaveSettings(json& o_json)
{
	if (!presets.empty()) {
		settings.selectedPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
	}
	if (!definitions.empty()) {
		settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
	}
	o_json = settings;
}

void StockingMaterial::RestoreDefaultSettings()
{
	settings = {};
	ClearBakedSnapshots();
	InvalidateGeometryLookupCache();
}

void StockingMaterial::LoadDefinitions()
{
	definitions.clear();
	byTexture.clear();
	loadedDefinitions = false;

	const std::filesystem::path dir = std::filesystem::path("Data") / "StockingMaterials";
	std::error_code ec;
	if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
		status = "Data\\StockingMaterials not found";
		return;
	}

	int files = 0;
	int failed = 0;
	for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
		if (ec) {
			break;
		}
		if (!entry.is_regular_file() || entry.path().extension() != ".json") {
			continue;
		}
		++files;

		try {
			std::ifstream stream(entry.path());
			if (!stream) {
				throw std::runtime_error("cannot open file");
			}
			json config;
			stream >> config;

			StockingDefinition def;
			def.sourceFile = entry.path().string();
			def.name = config.value("name", entry.path().stem().string());
			def.targetRoot = config.value("targetRoot", TargetRootFromName(def.name));
			def.targetActorFormID = config.value("targetActorFormID", kStockingPlayerRefFormID);
			if (def.targetActorFormID == 0) {
				def.targetActorFormID = kStockingPlayerRefFormID;
			}
			def.targetActorName = config.value("targetActorName", std::string{});
			def.textures = config.value("textures", std::vector<std::string>{});
			def.normalTextures = config.value("normalTextures", std::vector<std::string>{});
			def.presetId = config.value("preset", std::string{});
			def.glossiness = config.value("glossiness", def.glossiness);
			def.specularMult = config.value("specularMult", def.specularMult);
			def.anisotropy = config.value("anisotropy", def.anisotropy);
			def.fineWeight = config.value("fineWeight", def.fineWeight);
			def.normalStrength = config.value("normalStrength", def.normalStrength);
			def.fiberRotation = config.value("fiberRotation", def.fiberRotation);
			def.knitStrength = config.value("knitStrength", def.knitStrength);
			def.knitShading = config.value("knitShading", def.knitShading);
			def.knitScale = config.value("knitScale", def.knitScale);
			def.knitRotation = config.value("knitRotation", def.knitRotation);
			def.knitCustomPath = config.value("knitCustomPath", def.knitCustomPath);
			def.knitTargetStd = config.value("knitTargetStd", def.knitTargetStd);
			def.knitFlipY = config.value("knitFlipY", def.knitFlipY);
			def.aoStrength = std::clamp(config.value("aoStrength", def.aoStrength), 0.0f, 1.0f);
			const bool hsb01 = config.value("hsb01", false);
			def.tintHue = config.value("tintHue", def.tintHue);
			if (!hsb01) {
				def.tintHue /= 360.0f;  // legacy definitions stored hue in degrees (-180..180)
			}
			def.tintHue -= std::floor(def.tintHue);  // wrap into 0..1 turns
			def.highlightHue = std::clamp(config.value("highlightHue", def.tintHue), 0.0f, 1.0f);
			def.tintSaturation = std::clamp(config.value("tintSaturation", def.tintSaturation), 0.0f, 1.0f);
			def.tintOverride = config.value("tintOverride", def.tintOverride);
			def.alphaDrivenTint = std::clamp(config.value("alphaDrivenTint", def.alphaDrivenTint), 0.0f, 1.0f);
			if (config.contains("tintColorValue")) {
				def.tintColorValue = config.value("tintColorValue", def.tintColorValue);
			} else {
				// Legacy files used tintValue as the tint colour's HSV value (v15 and the first 2.0 build).
				def.tintColorValue = config.value("tintValue", def.tintColorValue);
			}
			def.tintColorValue = std::clamp(def.tintColorValue, 0.0f, 1.0f);
			def.tintSpecularTint = config.value("tintSpecularTint", def.tintSpecularTint);
			def.tintThickness = config.value("tintThickness", def.tintThickness);
			def.transparency = std::clamp(config.value("transparency", def.transparency), 0.0f, 1.0f);
			def.overallOpacity = std::clamp(config.value("overallOpacity", def.overallOpacity), 0.0f, 1.0f);

			for (auto& texture : def.textures) {
				texture = NormalizeTexturePath(texture);
			}
			def.textures.erase(
				std::remove_if(def.textures.begin(), def.textures.end(), [](const std::string& a_texture) {
					return IsExcludedSkinTexture(a_texture);
				}),
				def.textures.end());
			def.normalTextures.erase(
				std::remove_if(def.normalTextures.begin(), def.normalTextures.end(), [](const std::string& a_texture) {
					return IsExcludedSkinTexture(a_texture);
				}),
				def.normalTextures.end());
			if (def.textures.empty()) {
				++failed;
				continue;
			}
			definitions.push_back(std::move(def));
		} catch (const std::exception& e) {
			++failed;
			logger::warn("[StockingMaterial] failed to load {}: {}", entry.path().string(), e.what());
		}
	}

	for (std::size_t i = 0; i < definitions.size(); ++i) {
		for (const auto& texture : definitions[i].textures) {
			byTexture.try_emplace(texture, i);
		}
	}

	loadedDefinitions = !definitions.empty();
	status = std::format("{} definition(s), {} file(s), {} failed", definitions.size(), files, failed);
	logger::info("[StockingMaterial] {}", status);
}

eastl::unique_ptr<Texture2D> StockingMaterial::CreateDataTexture(const StockingDefinition& a_definition) const
{
	auto* device = globals::d3d::device;
	if (!device) {
		return nullptr;
	}

	const auto values = MakeStockingParams(a_definition, settings.enabled);

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = 8;
	desc.Height = 1;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.SampleDesc = { 1, 0 };
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA data{};
	data.pSysMem = values.data();
	data.SysMemPitch = sizeof(float) * 4 * 8;

	ID3D11Texture2D* texture = nullptr;
	if (FAILED(device->CreateTexture2D(&desc, &data, &texture))) {
		logger::error("[StockingMaterial] failed to create data texture for '{}'", a_definition.name);
		return nullptr;
	}

	auto wrapped = eastl::make_unique<Texture2D>(texture, "StockingMaterial::Params");
	D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srv.Texture2D.MostDetailedMip = 0;
	srv.Texture2D.MipLevels = 1;
	wrapped->CreateSRV(srv);
	return wrapped;
}

void StockingMaterial::RebuildDataTextures()
{
	for (auto& preset : presets) {
		preset.dataTexture = CreateDataTexture(preset);
		preset.dataSnapshot = MakeStockingParams(preset, settings.enabled);
	}
}

void StockingMaterial::LoadPresets()
{
	presets.clear();
	const std::filesystem::path dir = std::filesystem::path("Data") / "StockingMaterials" / "Presets";
	std::error_code ec;
	if (std::filesystem::exists(dir, ec) && std::filesystem::is_directory(dir, ec)) {
		for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
			if (ec) {
				break;
			}
			if (!entry.is_regular_file() || entry.path().extension() != ".json") {
				continue;
			}
			try {
				std::ifstream stream(entry.path());
				if (!stream) {
					throw std::runtime_error("cannot open preset file");
				}
				json config;
				stream >> config;
				StockingDefinition preset;
				preset.sourceFile = entry.path().string();
				preset.presetId = config.value("preset", entry.path().stem().string());
				preset.name = config.value("name", preset.presetId);
				LoadPresetParameters(config, preset);
				presets.push_back(std::move(preset));
			} catch (const std::exception& e) {
				logger::warn("[StockingMaterial] failed to load preset {}: {}", entry.path().string(), e.what());
			}
		}
	}

	if (presets.empty()) {
		StockingDefinition preset;
		preset.presetId = "preset_1";
		preset.name = "Preset 1";
		preset.sourceFile = (dir / "preset_1.json").generic_string();
		if (!definitions.empty()) {
			CopyDefinitionParameters(definitions[0], preset);
		}
		preset.presetId = "preset_1";
		preset.name = "Preset 1";
		preset.sourceFile = (dir / "preset_1.json").generic_string();
		SaveDefinition(preset);
		presets.push_back(std::move(preset));
	}

	std::sort(presets.begin(), presets.end(), [](const StockingDefinition& a, const StockingDefinition& b) {
		return a.presetId < b.presetId;
	});

	if (!presets.empty()) {
		for (auto& def : definitions) {
			if (def.presetId.empty() || !FindPreset(def.presetId)) {
				def.presetId = presets.front().presetId;
			}
		}
	}
}

void StockingMaterial::ClearBakedSnapshots()
{
	bakedSnapshots.clear();
}

bool StockingMaterial::LoadBakedSnapshots()
{
	ClearBakedSnapshots();
	if (!settings.bakedShader) {
		return false;
	}

	const std::filesystem::path dir = std::filesystem::path("Data") / "StockingMaterials" / "BakeJobs";
	std::error_code ec;
	if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
		logger::info("[StockingMaterial] Baked Shader: no BakeJobs folder");
		return false;
	}

	for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
		if (ec) {
			break;
		}
		if (!entry.is_regular_file() || entry.path().extension() != ".json") {
			continue;
		}
		try {
			std::ifstream stream(entry.path());
			if (!stream) {
				throw std::runtime_error("cannot open bake job");
			}
			json job;
			stream >> job;
			if (job.value("kind", std::string()) != "StockingMaterialBakeJob") {
				continue;
			}
			if (job.value("schemaVersion", 0) != 1) {
				logger::warn("[StockingMaterial] Baked Shader: unsupported Bake Texture schema in '{}'", entry.path().string());
				continue;
			}
			const json& equipment = job.at("equipment");
			StockingBakedSnapshot snapshot;
			snapshot.jobPath = entry.path().string();
			snapshot.equipmentSourceFile = equipment.value("sourceFile", std::string{});
			snapshot.equipmentName = equipment.value("name", std::string{});
			snapshot.targetRoot = equipment.value("targetRoot", std::string{});
			snapshot.targetActorFormID = equipment.value("targetActorFormID", kStockingPlayerRefFormID);
			snapshot.presetId = equipment.value("presetId", std::string{});
			snapshot.textures = equipment.value("textures", std::vector<std::string>{});
			for (auto& texture : snapshot.textures) {
				texture = NormalizeTexturePath(texture);
			}
			snapshot.textures.erase(
				std::remove_if(snapshot.textures.begin(), snapshot.textures.end(), [](const std::string& a_texture) {
					return IsExcludedSkinTexture(a_texture);
				}),
				snapshot.textures.end());
			std::sort(snapshot.textures.begin(), snapshot.textures.end());

			LoadPresetParameters(job.at("parameters"), snapshot.parameters);
			snapshot.parameters.sourceFile = snapshot.jobPath;
			snapshot.parameters.presetId = snapshot.presetId;
			snapshot.parameters.name = snapshot.equipmentName.empty() ? std::string("Baked Shader") : snapshot.equipmentName;
			snapshot.parameters.dataTexture = CreateDataTexture(snapshot.parameters);
			snapshot.parameters.dataSnapshot = MakeStockingParams(snapshot.parameters, settings.enabled);
			if (!snapshot.parameters.dataTexture) {
				logger::warn("[StockingMaterial] Baked Shader snapshot '{}' has no data texture", snapshot.jobPath);
			}
			logger::info("[StockingMaterial] Baked Shader snapshot loaded: equipment '{}' (preset '{}') from '{}'",
				snapshot.equipmentName, snapshot.presetId, snapshot.jobPath);
			bakedSnapshots.push_back(std::move(snapshot));
		} catch (const std::exception& e) {
			logger::warn("[StockingMaterial] failed to load Bake Texture snapshot '{}': {}", entry.path().string(), e.what());
		}
	}

	if (ec) {
		logger::warn("[StockingMaterial] Baked Shader: error while scanning BakeJobs: {}", ec.message());
	}
	logger::info("[StockingMaterial] Baked Shader: loaded {} Bake Texture snapshot(s)", bakedSnapshots.size());
	return !bakedSnapshots.empty();
}

const StockingBakedSnapshot* StockingMaterial::FindBakedSnapshotForDefinition(const StockingDefinition& a_definition) const
{
	if (a_definition.provisional) {
		return nullptr;
	}

	const std::string source = NormalizeTexturePath(a_definition.sourceFile);
	std::vector<std::string> definitionTextures = a_definition.textures;
	for (auto& texture : definitionTextures) {
		texture = NormalizeTexturePath(texture);
	}
	std::sort(definitionTextures.begin(), definitionTextures.end());

	for (const auto& snapshot : bakedSnapshots) {
		if (!source.empty() && !snapshot.equipmentSourceFile.empty() &&
			NormalizeTexturePath(snapshot.equipmentSourceFile) == source) {
			return &snapshot;
		}
	}

	for (const auto& snapshot : bakedSnapshots) {
		if (snapshot.equipmentName != a_definition.name) {
			continue;
		}
		if (snapshot.targetActorFormID != a_definition.targetActorFormID) {
			continue;
		}
		const std::string snapshotRoot = snapshot.targetRoot.empty() ? TargetRootFromName(snapshot.equipmentName) : snapshot.targetRoot;
		if (!snapshotRoot.empty() && !TargetRootMatches(a_definition, snapshotRoot)) {
			continue;
		}
		if (!snapshot.textures.empty() && snapshot.textures != definitionTextures) {
			continue;
		}
		return &snapshot;
	}
	return nullptr;
}

bool StockingMaterial::ReloadDefinitions()
{
	LoadDefinitions();
	LoadPresets();
	for (auto& preset : presets) {
		if (!preset.knitCustomPath.empty()) {
			LoadCustomKnit(preset);
		}
	}
	RebuildDataTextures();
	ClearBakedSnapshots();
	if (settings.bakedShader) {
		LoadBakedSnapshots();
	}
	InvalidateBindingRenderPasses();
	return loadedDefinitions;
}

const StockingDefinition* StockingMaterial::FindActiveDefinitionByMaterial(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!settings.enabled) {
		return nullptr;
	}
	if (!a_material || !a_material->diffuseTexture) {
		return nullptr;
	}
	const char* name = a_material->diffuseTexture->name.c_str();
	if (!name || !*name) {
		return nullptr;
	}
	const std::string normalized = NormalizeTexturePath(name);
	const auto it = byTexture.find(normalized);
	if (it != byTexture.end() && !definitions[it->second].provisional &&
		definitions[it->second].targetActorFormID == kStockingPlayerRefFormID) {
		return &definitions[it->second];
	}
	// A provisional scan-preview target can shadow an active item in byTexture
	// when they share a texture. Always fall back to the live player-scoped active list.
	for (const auto& definition : definitions) {
		if (definition.provisional || definition.targetActorFormID != kStockingPlayerRefFormID) {
			continue;
		}
		if (std::any_of(definition.textures.begin(), definition.textures.end(), [&](const std::string& texture) {
				return texture == normalized;
			})) {
			return &definition;
		}
	}
	return nullptr;
}

const StockingDefinition* StockingMaterial::FindDefinition(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!settings.enabled) {
		return nullptr;
	}
	if (!a_material || !a_material->diffuseTexture) {
		return nullptr;
	}
	const char* name = a_material->diffuseTexture->name.c_str();
	if (!name || !*name) {
		return nullptr;
	}
	const std::string normalized = NormalizeTexturePath(name);
	// The currently selected scan target has priority over active equipment.
	const auto live = byTexture.find(normalized);
	if (live != byTexture.end() && definitions[live->second].provisional &&
		definitions[live->second].targetActorFormID == kStockingPlayerRefFormID) {
		return &definitions[live->second];
	}
	return FindActiveDefinitionByMaterial(a_material);
}

const StockingDefinition* StockingMaterial::FindPreset(const std::string& a_id) const
{
	if (presets.empty()) {
		return nullptr;
	}
	if (a_id.empty()) {
		return &presets.front();
	}
	for (const auto& preset : presets) {
		if (_stricmp(preset.presetId.c_str(), a_id.c_str()) == 0) {
			return &preset;
		}
	}
	return nullptr;
}

const StockingDefinition* StockingMaterial::FindPresetForMaterial(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (const auto* def = FindDefinition(a_material)) {
		return FindPreset(def->presetId);
	}
	return nullptr;
}

bool StockingMaterial::MaterialMatchesAnyStockingTexture(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!a_material || !a_material->diffuseTexture) {
		return false;
	}
	const char* name = a_material->diffuseTexture->name.c_str();
	if (!name || !*name) {
		return false;
	}
	return byTexture.find(NormalizeTexturePath(name)) != byTexture.end();
}

StockingMaterial::GeometryBinding StockingMaterial::ResolveGeometryBinding(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!settings.enabled) {
		return {};
	}

	auto& cache = GetGeometryLookupCache();
	if (a_geometry) {
		const std::uint32_t frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
		const std::uint64_t epoch = geometryLookupEpoch.load(std::memory_order_relaxed);
		if (cache.frame != frame || cache.epoch != epoch) {
			cache.entries.clear();
			cache.actorRoots.clear();
			cache.actorRootsBuilt = false;
			cache.frame = frame;
			cache.epoch = epoch;
		}
		if (const auto it = cache.entries.find(a_geometry); it != cache.entries.end()) {
			return it->second;
		}
	}

	// The diffuse-texture lookup is the cheap admission test: it rejects almost all
	// scene geometry without walking parent chains. It is not the final identity when
	// the geometry has an actor-owned garment subtree.
	if (!MaterialMatchesAnyStockingTexture(a_material)) {
		return {};
	}

	std::uint32_t ownerFormID = 0;
	std::string garmentRoot;
	bool owned = false;
	if (a_geometry) {
		if (!cache.actorRootsBuilt) {
			cache.actorRootsBuilt = true;
			cache.actorRoots.clear();
			std::unordered_set<std::uint32_t> seen;
			auto addActorRoot = [&](std::uint32_t a_formID) {
				if (a_formID == 0 || !seen.insert(a_formID).second) {
					return;
				}
				RE::Actor* actor = a_formID == kStockingPlayerRefFormID ? RE::PlayerCharacter::GetSingleton() : RE::TESForm::LookupByID<RE::Actor>(a_formID);
				if (actor) {
					if (const auto* actorRoot = actor->Get3D()) {
						cache.actorRoots.try_emplace(actorRoot, a_formID);
					}
				}
			};
			addActorRoot(kStockingPlayerRefFormID);
			for (const auto& definition : definitions) {
				addActorRoot(definition.targetActorFormID);
			}
		}

		// The geometry's owning actor subtree is the stable equipment identity. This
		// is a read-only parent walk; no pointers are stored on the model/material.
		const RE::NiAVObject* node = a_geometry;
		for (int depth = 0; depth < 64 && node; ++depth) {
			const RE::NiNode* parent = node->parent;
			if (!parent) {
				break;
			}
			if (const auto it = cache.actorRoots.find(parent); it != cache.actorRoots.end()) {
				ownerFormID = it->second;
				garmentRoot = node->name.c_str();
				owned = true;
				break;
			}
			node = parent;
		}
	}

	const StockingDefinition* resolved = nullptr;
	if (owned) {
		for (const auto& definition : definitions) {
			if (definition.provisional && definition.targetActorFormID == ownerFormID && TargetRootMatches(definition, garmentRoot)) {
				resolved = &definition;
				break;
			}
		}
		if (!resolved) {
			for (const auto& equipment : definitions) {
				if (!equipment.provisional && equipment.targetActorFormID == ownerFormID && TargetRootMatches(equipment, garmentRoot)) {
					resolved = &equipment;
					break;
				}
			}
		}
	}

	// Compatibility fallback for legacy player targets or geometry that has not been
	// assigned a target root yet. NPC-targeted definitions only bind to their actor.
	if (!resolved) {
		resolved = FindActiveDefinitionByMaterial(a_material);
	}
	if (!resolved) {
		return {};
	}

	GeometryBinding result;
	result.definition = resolved;
	result.preset = FindPreset(resolved->presetId);
	if (settings.bakedShader) {
		if (const auto* snapshot = FindBakedSnapshotForDefinition(*resolved); snapshot && snapshot->parameters.dataTexture) {
			result.baked = &snapshot->parameters;
		}
	}
	if (a_geometry) {
		cache.entries.emplace(a_geometry, result);
	}
	return result;
}

const StockingDefinition* StockingMaterial::FindDefinitionForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const
{
	return ResolveGeometryBinding(a_geometry, a_material).definition;
}

const StockingDefinition* StockingMaterial::FindPresetForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const
{
	return ResolveGeometryBinding(a_geometry, a_material).preset;
}

const StockingDefinition* StockingMaterial::FindParamSourceForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const
{
	const GeometryBinding binding = ResolveGeometryBinding(a_geometry, a_material);
	return binding.baked ? binding.baked : binding.preset;
}

const StockingDefinition* StockingMaterial::FindParamSourceForMaterial(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!settings.enabled) {
		return nullptr;
	}
	const StockingDefinition* definition = FindDefinition(a_material);
	if (!definition) {
		return nullptr;
	}
	if (settings.bakedShader) {
		if (const auto* snapshot = FindBakedSnapshotForDefinition(*definition); snapshot && snapshot->parameters.dataTexture) {
			return &snapshot->parameters;
		}
	}
	return FindPreset(definition->presetId);
}

bool StockingMaterial::IsBakedShaderForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const
{
	return ResolveGeometryBinding(a_geometry, a_material).baked != nullptr;
}

bool StockingMaterial::IsShaderHijackMaterial(const RE::BSLightingShaderMaterialBase* a_material, const RE::BSGeometry* a_geometry) const
{
	if (!settings.enabled || !shaderHijackTest.load(std::memory_order_relaxed) || !a_material) {
		return false;
	}
	if (a_material->GetType() != RE::BSShaderMaterial::Type::kLighting) {
		return false;
	}
	if (IsStockingMaterial(a_material)) {
		return false;
	}
	// Same special-material exclusions as the regular conversion path.
	const auto feature = a_material->GetFeature();
	if (feature == RE::BSShaderMaterial::Feature::kEye || feature == RE::BSShaderMaterial::Feature::kFaceGen ||
		feature == RE::BSShaderMaterial::Feature::kFaceGenRGBTint) {
		return false;
	}
	return (a_geometry ? FindParamSourceForGeometry(a_geometry, a_material) : FindParamSourceForMaterial(a_material)) != nullptr;
}

bool StockingMaterial::EnsureStockingMaterial(RE::BSLightingShaderProperty* a_property)
{
	if (!settings.enabled) {
		return false;
	}
	if (!a_property || !a_property->material) {
		return false;
	}
	if (a_property->material->GetType() != RE::BSShaderMaterial::Type::kLighting) {
		return false;
	}

	auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);

	if (IsStockingMaterial(a_property->material)) {
		return true;
	}

	// Material types with a dedicated shading path are never converted.
	const auto feature = base->GetFeature();
	if (feature == RE::BSShaderMaterial::Feature::kEye || feature == RE::BSShaderMaterial::Feature::kFaceGen ||
		feature == RE::BSShaderMaterial::Feature::kFaceGenRGBTint) {
		return false;
	}
	const auto* def = FindDefinition(base);
	if (!def) {
		return false;
	}

	const std::string textureName = base->diffuseTexture ? base->diffuseTexture->name.c_str() : "";
	BSLightingShaderMaterialStocking temp;
	temp.CopyMembers(base);
	a_property->SetMaterial(&temp, true);

	const bool converted = IsStockingMaterial(a_property->material);
	if (converted) {
		logger::info("[StockingMaterial] converted '{}' -> '{}' (feature was {})", def->name, textureName, static_cast<int>(feature));
	} else {
		logger::warn("[StockingMaterial] matched '{}' but conversion failed (feature {})", textureName, static_cast<int>(feature));
	}
	return converted;
}

void StockingMaterial::ScanConsoleSelectedActor()
{
	const auto selectedRef = RE::Console::GetSelectedRef();
	auto* actor = selectedRef ? selectedRef->As<RE::Actor>() : nullptr;
	if (!actor && !selectedRef) {
		const auto capturedFormID = capturedConsoleActorFormID.load(std::memory_order_relaxed);
		if (capturedFormID != 0) {
			actor = RE::TESForm::LookupByID<RE::Actor>(capturedFormID);
		}
	}
	if (!actor) {
		scanStatus = T("feature.stocking_material.scan_no_actor", "No actor is selected in the console.");
		logger::warn("[StockingMaterial] scan: no console-selected actor");
		return;
	}

	auto* root = actor->Get3D();
	auto* rootNode = root ? root->AsNode() : nullptr;
	if (!rootNode) {
		scanStatus = T("feature.stocking_material.scan_actor_no_3d", "The console-selected actor has no loaded 3D.");
		logger::warn("[StockingMaterial] scan: selected actor '{}' ({:08X}) has no 3D", actor->GetName(), actor->GetFormID());
		return;
	}

	RemoveProvisionalTarget();
	previewTargetName.clear();
	previewTargetTextures.clear();
	scanEntries.clear();
	scanStatus.clear();
	targetStatus.clear();
	selectedScanIndex = -1;
	scanActorFormID = actor->GetFormID();
	scanActorName = actor->GetName();
	scanActorValid = true;

	for (const auto& childPtr : rootNode->GetChildren()) {
		auto* child = childPtr.get();
		if (!child) {
			continue;
		}
		ScanEntry entry;
		entry.name = child->name.c_str();
		CollectScanMaterials(child, entry);
		if (entry.meshCount == 0 || entry.textures.empty()) {
			continue;
		}
		entry.texture = entry.textures.front();
		scanEntries.push_back(std::move(entry));
	}

	logger::info("[StockingMaterial] scan target actor '{}' ({:08X})", scanActorName, scanActorFormID);
	logger::info("[StockingMaterial] scan: {} garment subtree(s)", scanEntries.size());
	for (std::size_t i = 0; i < scanEntries.size(); ++i) {
		const auto& entry = scanEntries[i];
		logger::info("[StockingMaterial] scan [{}] '{}' meshes={} texture='{}'", i, entry.name, entry.meshCount, entry.texture);
		for (const auto& texture : entry.textures) {
			logger::info("[StockingMaterial] scan     tex '{}'", texture);
		}
		for (const auto& normal : entry.normalTextures) {
			logger::info("[StockingMaterial] scan     normal '{}'", normal);
		}
	}
	scanStatus = std::format("{} garment(s) scanned", scanEntries.size());
}

int StockingMaterial::CreateTargetDefinition(const ScanEntry& a_entry, const std::unordered_set<std::string>& a_textures)
{
	if (a_textures.empty()) {
		return -1;
	}

	std::vector<std::string> textures(a_textures.begin(), a_textures.end());
	std::sort(textures.begin(), textures.end());

	StockingDefinition newDef;
	if (!presets.empty()) {
		const int currentPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
		CopyDefinitionParameters(presets[currentPreset], newDef);
		newDef.presetId = presets[currentPreset].presetId;
	}

	std::string label = a_entry.name;
	const auto firstNonSpace = label.find_first_not_of(" \t\r\n");
	const auto lastNonSpace = label.find_last_not_of(" \t\r\n");
	label = firstNonSpace == std::string::npos ? std::string{} : label.substr(firstNonSpace, lastNonSpace - firstNonSpace + 1);
	if (label.empty() || label.front() == '(') {
		const std::string pathStem = std::filesystem::path(GetScanEntryDisplayPath(a_entry)).stem().string();
		if (!pathStem.empty()) {
			label = pathStem;
		}
	}
	if (label.empty()) {
		label = "target";
	}

	std::string seed = label;
	for (const auto& texture : textures) {
		seed += "|" + texture;
	}
	const std::string fileName = std::format("target_{}_{:016X}.json", SanitizeFileComponent(label, "target"), Fnv1a64(seed));
	newDef.name = label + " (target)";
	newDef.targetRoot = a_entry.name;
	newDef.targetActorFormID = scanActorFormID;
	newDef.targetActorName = scanActorFormID == kStockingPlayerRefFormID ? std::string{} : scanActorName;
	newDef.textures = std::move(textures);
	newDef.normalTextures = a_entry.normalTextures;
	std::sort(newDef.normalTextures.begin(), newDef.normalTextures.end());
	newDef.normalTextures.erase(std::unique(newDef.normalTextures.begin(), newDef.normalTextures.end()), newDef.normalTextures.end());
	newDef.sourceFile = (std::filesystem::path("Data") / "StockingMaterials" / fileName).generic_string();
	if (!SaveDefinition(newDef)) {
		logger::warn("[StockingMaterial] target preset save failed: {}", newDef.sourceFile);
	}

	const int index = static_cast<int>(definitions.size());
	definitions.push_back(std::move(newDef));
	for (const auto& texture : a_textures) {
		byTexture.try_emplace(texture, index);
	}
	loadedDefinitions = true;
	definitions[index].dataTexture = CreateDataTexture(definitions[index]);
	definitions[index].dataSnapshot = MakeStockingParams(definitions[index], settings.enabled);
	if (!definitions[index].knitCustomPath.empty()) {
		LoadCustomKnit(definitions[index]);
	}
	logger::info("[StockingMaterial] created target preset '{}' at '{}' (targetRoot '{}')", definitions[index].name, definitions[index].sourceFile, definitions[index].targetRoot);
	return index;
}

void StockingMaterial::InvalidateBindingRenderPasses()
{
	InvalidateGeometryLookupCache();
	InvalidateAllRenderPassesImpl();
}

void StockingMaterial::InvalidateGeometryLookupCache()
{
	geometryLookupEpoch.fetch_add(1, std::memory_order_relaxed);
}

void StockingMaterial::RebuildTextureIndex()
{
	byTexture.clear();
	for (std::size_t i = 0; i < definitions.size(); ++i) {
		if (definitions[i].provisional) {
			continue;
		}
		for (const auto& texture : definitions[i].textures) {
			byTexture.try_emplace(texture, i);
		}
	}
	// The scan-preview equipment deliberately overrides its target textures.
	for (std::size_t i = 0; i < definitions.size(); ++i) {
		if (!definitions[i].provisional) {
			continue;
		}
		for (const auto& texture : definitions[i].textures) {
			byTexture[texture] = i;
		}
	}
}

int StockingMaterial::CreateProvisionalTarget(const ScanEntry& a_entry, const std::unordered_set<std::string>& a_textures)
{
	RemoveProvisionalTarget();
	if (a_textures.empty()) {
		return -1;
	}
	std::vector<std::string> textures(a_textures.begin(), a_textures.end());
	std::sort(textures.begin(), textures.end());

	StockingDefinition newDef;
	if (!presets.empty()) {
		const int currentPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
		CopyDefinitionParameters(presets[currentPreset], newDef);
		newDef.presetId = presets[currentPreset].presetId;
	}

	std::string label = a_entry.name;
	const auto firstNonSpace = label.find_first_not_of(" \t\r\n");
	const auto lastNonSpace = label.find_last_not_of(" \t\r\n");
	label = firstNonSpace == std::string::npos ? std::string{} : label.substr(firstNonSpace, lastNonSpace - firstNonSpace + 1);
	if (label.empty() || label.front() == '(') {
		auto normalized = NormalizeTexturePath(a_entry.textures.empty() ? std::string{} : a_entry.textures.front());
		const std::string pathStem = std::filesystem::path(normalized).stem().string();
		if (!pathStem.empty()) {
			label = pathStem;
		}
	}
	if (label.empty()) {
		label = "target";
	}
	newDef.name = label + " (preview)";
	newDef.targetRoot = a_entry.name;
	newDef.targetActorFormID = scanActorFormID;
	newDef.targetActorName = scanActorFormID == kStockingPlayerRefFormID ? std::string{} : scanActorName;
	newDef.textures = std::move(textures);
	newDef.normalTextures = a_entry.normalTextures;
	std::sort(newDef.normalTextures.begin(), newDef.normalTextures.end());
	newDef.normalTextures.erase(std::unique(newDef.normalTextures.begin(), newDef.normalTextures.end()), newDef.normalTextures.end());
	newDef.provisional = true;
	newDef.sourceFile.clear();

	const int index = static_cast<int>(definitions.size());
	definitions.push_back(std::move(newDef));
	loadedDefinitions = true;
	RebuildTextureIndex();
	InvalidateBindingRenderPasses();
	logger::info("[StockingMaterial] preview candidate '{}' uses preset '{}'", label, definitions[index].presetId);
	return index;
}

void StockingMaterial::RemoveProvisionalTarget()
{
	bool removed = false;
	for (auto it = definitions.begin(); it != definitions.end();) {
		if (it->provisional) {
			it = definitions.erase(it);
			removed = true;
		} else {
			++it;
		}
	}
	if (removed) {
		settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, std::max(0, static_cast<int>(definitions.size()) - 1));
		loadedDefinitions = !definitions.empty();
		RebuildTextureIndex();
		InvalidateBindingRenderPasses();
	}
}

bool StockingMaterial::CommitProvisionalTarget(std::string& a_outPath)
{
	a_outPath.clear();
	int provisionalIndex = -1;
	for (int i = 0; i < static_cast<int>(definitions.size()); ++i) {
		if (definitions[i].provisional) {
			provisionalIndex = i;
			break;
		}
	}
	if (provisionalIndex < 0) {
		return false;
	}

	auto& def = definitions[provisionalIndex];
	std::string label = def.name;
	const std::string suffix = " (preview)";
	if (label.size() >= suffix.size() && label.ends_with(suffix)) {
		label.resize(label.size() - suffix.size());
	}
	if (!presets.empty()) {
		const int currentPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
		CopyDefinitionParameters(presets[currentPreset], def);
		def.presetId = presets[currentPreset].presetId;
	}
	std::string seed = label;
	for (const auto& texture : def.textures) {
		seed += "|" + texture;
	}
	const std::string fileName = std::format("target_{}_{:016X}.json", SanitizeFileComponent(label, "target"), Fnv1a64(seed));
	def.name = label;
	def.sourceFile = (std::filesystem::path("Data") / "StockingMaterials" / fileName).generic_string();
	def.provisional = false;
	if (!SaveDefinition(def)) {
		logger::warn("[StockingMaterial] failed to save added equipment '{}'", def.name);
		def.provisional = true;
		return false;
	}
	loadedDefinitions = !definitions.empty();
	RebuildTextureIndex();
	InvalidateBindingRenderPasses();
	settings.selectedDefinition = provisionalIndex;
	a_outPath = def.sourceFile;
	logger::info("[StockingMaterial] added equipment '{}' for actor {:08X} bound to preset '{}' at '{}' (targetRoot '{}')", def.name, def.targetActorFormID, def.presetId, a_outPath, def.targetRoot);
	return true;
}

void StockingMaterial::SelectScanEntry(int a_index)
{
	if (a_index < 0 || a_index >= static_cast<int>(scanEntries.size())) {
		return;
	}
	const auto& entry = scanEntries[a_index];
	std::unordered_set<std::string> entryTextures;
	for (const auto& texture : entry.textures) {
		const std::string normalized = NormalizeTexturePath(texture);
		if (!normalized.empty()) {
			entryTextures.insert(normalized);
		}
	}
	if (entryTextures.empty()) {
		targetStatus = T("feature.stocking_material.target_needs_definition", "No BaseColor path was found for this garment.");
		return;
	}

	RemoveProvisionalTarget();
	if (presets.empty()) {
		targetStatus = T("feature.stocking_material.target_preset_requires_preset", "No preset is loaded; add a preset first.");
		return;
	}
	if (CreateProvisionalTarget(entry, entryTextures) < 0) {
		targetStatus = T("feature.stocking_material.target_preset_failed", "Could not create a target preset for this garment.");
		return;
	}
	selectedScanIndex = a_index;
	previewTargetName = entry.name;
	previewTargetTextures = std::move(entryTextures);
	targetStatus.clear();
	logger::info("[StockingMaterial] scanning preview for '{}' ({} BaseColor, {} Normal); click Add to activate", previewTargetName,
		previewTargetTextures.size(), entry.normalTextures.size());
}

void StockingMaterial::ClearPreviewTarget()
{
	RemoveProvisionalTarget();
	selectedScanIndex = -1;
	previewTargetName.clear();
	previewTargetTextures.clear();
	targetStatus.clear();
}

std::string StockingMaterial::GetScanEntryDisplayPath(const ScanEntry& a_entry) const
{
	for (const auto& texture : a_entry.textures) {
		const std::string normalized = NormalizeTexturePath(texture);
		if (byTexture.find(normalized) != byTexture.end()) {
			return normalized;
		}
	}
	return a_entry.textures.empty() ? std::string{} : NormalizeTexturePath(a_entry.textures.front());
}

bool StockingMaterial::SaveDefinition(const StockingDefinition& a_definition) const
{
	json config;
	config["name"] = a_definition.name;
	if (!a_definition.targetRoot.empty()) {
		config["targetRoot"] = a_definition.targetRoot;
		config["targetActorFormID"] = a_definition.targetActorFormID;
		if (!a_definition.targetActorName.empty()) {
			config["targetActorName"] = a_definition.targetActorName;
		}
	}
	config["textures"] = a_definition.textures;
	if (!a_definition.normalTextures.empty()) {
		config["normalTextures"] = a_definition.normalTextures;
	}
	if (!a_definition.presetId.empty()) {
		config["preset"] = a_definition.presetId;
	}
	AddStockingParameters(config, a_definition);

	std::filesystem::path path(a_definition.sourceFile);
	if (path.empty()) {
		path = std::filesystem::path("Data") / "StockingMaterials" / (a_definition.name + ".json");
	}
	std::error_code ec;
	std::filesystem::create_directories(path.parent_path(), ec);

	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	if (!out) {
		return false;
	}
	const std::string text = config.dump(2);
	out.write(text.data(), static_cast<std::streamsize>(text.size()));
	return out.good();
}

bool StockingMaterial::WriteBakeJob(StockingDefinition& a_equipment, const StockingDefinition& a_preset, std::string& a_outPath) const
{
	json job;
	job["schemaVersion"] = 1;
	job["kind"] = "StockingMaterialBakeJob";

	json equipment;
	equipment["name"] = a_equipment.name;
	equipment["targetActorFormID"] = a_equipment.targetActorFormID;
	if (!a_equipment.targetActorName.empty()) {
		equipment["targetActorName"] = a_equipment.targetActorName;
	}
	equipment["targetRoot"] = a_equipment.targetRoot;
	equipment["textures"] = a_equipment.textures;
	std::vector<std::string> normalTextures = a_equipment.normalTextures;
	if (RE::Actor* actor = a_equipment.targetActorFormID == kStockingPlayerRefFormID ? RE::PlayerCharacter::GetSingleton() : RE::TESForm::LookupByID<RE::Actor>(a_equipment.targetActorFormID)) {
		if (RE::NiAVObject* root = actor->Get3D()) {
			std::unordered_map<std::string, std::string> actorNormals;
			CollectNormalTextureMap(root, actorNormals);
			const auto addUnique = [&normalTextures](const std::string& a_normal) {
				if (!a_normal.empty() && std::find(normalTextures.begin(), normalTextures.end(), a_normal) == normalTextures.end()) {
					normalTextures.push_back(a_normal);
				}
			};
			for (const std::string& baseTexture : a_equipment.textures) {
				const std::string canonicalBase = CanonicalTexturePath(baseTexture);
				const auto found = actorNormals.find(canonicalBase);
				if (found != actorNormals.end()) {
					addUnique(found->second);
				}
			}
		}
	}
	std::sort(normalTextures.begin(), normalTextures.end());
	normalTextures.erase(std::unique(normalTextures.begin(), normalTextures.end()), normalTextures.end());
	if (normalTextures != a_equipment.normalTextures) {
		a_equipment.normalTextures = normalTextures;
		if (!a_equipment.sourceFile.empty() && !SaveDefinition(a_equipment)) {
			logger::warn("[StockingMaterial] could not persist Normal paths for '{}'", a_equipment.name);
		}
	}
	equipment["normalTextures"] = normalTextures;
	equipment["presetId"] = a_equipment.presetId;
	equipment["sourceFile"] = a_equipment.sourceFile;
	job["equipment"] = equipment;

	json preset;
	preset["presetId"] = a_preset.presetId;
	preset["name"] = a_preset.name;
	preset["sourceFile"] = a_preset.sourceFile;
	job["preset"] = preset;

	json parameters;
	AddStockingParameters(parameters, a_preset);
	job["parameters"] = parameters;

	const std::filesystem::path folder = std::filesystem::path("Data") / "StockingMaterials" / "BakeJobs";
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	if (ec) {
		logger::error("[StockingMaterial] bake job folder create failed: {}", ec.message());
		return false;
	}

	std::string stem;
	if (!a_equipment.sourceFile.empty()) {
		stem = std::filesystem::path(a_equipment.sourceFile).stem().string();
		const std::string targetPrefix = "target_";
		if (stem.starts_with(targetPrefix)) {
			stem.erase(0, targetPrefix.size());
		}
	}
	if (stem.empty()) {
		stem = std::format("{}_{:08X}", SanitizeFileComponent(a_equipment.name, "target"), a_equipment.targetActorFormID);
	}
	const std::filesystem::path jobPath = folder / std::format("bake_{}.json", SanitizeFileComponent(stem, "target"));
	std::ofstream out(jobPath, std::ios::binary | std::ios::trunc);
	if (!out) {
		logger::error("[StockingMaterial] bake job write failed: {}", jobPath.string());
		return false;
	}
	const std::string text = job.dump(2);
	out.write(text.data(), static_cast<std::streamsize>(text.size()));
	if (!out.good()) {
		logger::error("[StockingMaterial] bake job write failed: {}", jobPath.string());
		return false;
	}

	a_outPath = jobPath.string();
	logger::info("[StockingMaterial] bake job saved for '{}' (actor {:08X}, preset '{}', BaseColor {}, Normal {}) -> '{}'", a_equipment.name,
		a_equipment.targetActorFormID, a_preset.presetId, a_equipment.textures.size(), normalTextures.size(), a_outPath);
	return true;
}

void StockingMaterial::DrawSettings()
{
	if (!customNormalsScanned) {
		RefreshCustomNormals();
	}
	// Refresh live preset textures every frame. Keep this before the Baked Shader
	// early return so preview fallbacks and the global enable flag stay current.
	for (auto& preset : presets) {
		const auto values = MakeStockingParams(preset, settings.enabled);
		if (values != preset.dataSnapshot || !preset.dataTexture) {
			preset.dataTexture = CreateDataTexture(preset);
			preset.dataSnapshot = values;
		}
	}

	// ------------------------------------------------------------------ global switch
	{
		Util::SectionCard card("##StockingGlobalSwitch", ICON_TI_POWER, T("feature.stocking_material.global_switch", "Global Switch"));
		if (ImGui::Checkbox(T("feature.stocking_material.enable", "Enable Stocking Material"), &settings.enabled)) {
			InvalidateBindingRenderPasses();
		}
		Util::SettingHint(T("feature.stocking_material.enable_hint", "Off completely stops all Stocking rendering. Active Equipment, presets and scan data are kept."), false);
		if (ImGui::Checkbox(T("feature.stocking_material.baked_shader", "Baked Shader"), &settings.bakedShader)) {
			if (settings.bakedShader) {
				LoadBakedSnapshots();
			} else {
				ClearBakedSnapshots();
			}
			InvalidateBindingRenderPasses();
		}
		Util::SettingHint(T("feature.stocking_material.baked_shader_hint", "Uses each equipment's Bake Texture preset snapshot (re-run Bake Texture to update it) and skips the operations already baked into its maps. Turn it off to edit settings."), false);
		if (settings.bakedShader) {
			ImGui::TextDisabled("%s: %zu", T("feature.stocking_material.baked_snapshots", "Bake Texture snapshots"), bakedSnapshots.size());
			if (bakedSnapshots.empty()) {
				ImGui::TextDisabled("%s", T("feature.stocking_material.baked_no_snapshots", "No Bake Texture jobs found. Equipment without a snapshot stays on the preview shader."));
			}
		}
	}

	if (settings.bakedShader) {
		return;
	}

	if (!presets.empty()) {
		settings.selectedPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
	} else {
		settings.selectedPreset = 0;
	}

	if (presets.empty()) {
		ImGui::TextDisabled("%s", T("feature.stocking_material.presets_empty", "No presets loaded."));
		return;
	}
	auto drawRuntimeShader = [&](StockingDefinition& runtimeDef) {
		Util::SettingColumns columns("##StockingRuntimeColumns");

		const char* glossLabel = T("feature.stocking_material.glossiness", "Glossiness");
		Util::FitNextItemWithLabel(glossLabel);
		ImGui::SliderFloat(glossLabel, &runtimeDef.glossiness, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.glossiness_hint", "Controls the width of the highlight band."));

		const char* specLabel = T("feature.stocking_material.specular_mult", "Specular Multiplier");
		Util::FitNextItemWithLabel(specLabel);
		ImGui::SliderFloat(specLabel, &runtimeDef.specularMult, 0.0f, 20.0f, "%.2f");

		const char* anisoLabel = T("feature.stocking_material.anisotropy", "Anisotropy");
		Util::FitNextItemWithLabel(anisoLabel);
		ImGui::SliderFloat(anisoLabel, &runtimeDef.anisotropy, 0.0f, 1.0f, "%.2f");

		columns.Next();

		const char* fineLabel = T("feature.stocking_material.fine_weight", "Fine Lobe Weight");
		Util::FitNextItemWithLabel(fineLabel);
		ImGui::SliderFloat(fineLabel, &runtimeDef.fineWeight, 0.0f, 1.0f, "%.2f");

		const char* fiberLabel = T("feature.stocking_material.fiber_rotation", "Fibre Rotation");
		Util::FitNextItemWithLabel(fiberLabel);
		ImGui::SliderFloat(fiberLabel, &runtimeDef.fiberRotation, -180.0f, 180.0f, "%.0f°");

		columns.Next();

		const char* specularTintLabel = T("feature.stocking_material.tint_specular", "Highlight Strength");
		Util::FitNextItemWithLabel(specularTintLabel);
		ImGui::SliderFloat(specularTintLabel, &runtimeDef.tintSpecularTint, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.tint_specular_hint", "How strongly the specular highlight is recoloured toward Highlight Hue; independent of the main fabric tint."), false);

		const char* highlightHueLabel = T("feature.stocking_material.highlight_hue", "Highlight Hue");
		Util::FitNextItemWithLabel(highlightHueLabel);
		ImGui::SliderFloat(highlightHueLabel, &runtimeDef.highlightHue, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.highlight_hue_hint", "Highlight colour hue (HSB H), independent of the main tint: 0 = red, 1/3 = green, 2/3 = blue."), false);

		const char* thicknessLabel = T("feature.stocking_material.tint_thickness", "Thickness");
		Util::FitNextItemWithLabel(thicknessLabel);
		ImGui::SliderFloat(thicknessLabel, &runtimeDef.tintThickness, 0.0f, 2.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.tint_thickness_hint", "Thickness darkens grazing parts using the final BaseColor; active when greater than 0."));
	};

	auto addPreset = [&]() {
		if (presets.empty()) {
			return;
		}
		StockingDefinition newPreset;
		CopyDefinitionParameters(presets[settings.selectedPreset], newPreset);
		const std::filesystem::path presetDir = std::filesystem::path("Data") / "StockingMaterials" / "Presets";
		std::error_code ec;
		std::filesystem::create_directories(presetDir, ec);
		int number = 1;
		std::string presetId;
		std::filesystem::path presetPath;
		for (;; ++number) {
			presetId = std::format("preset_{}", number);
			presetPath = presetDir / (presetId + ".json");
			const bool idExists = std::any_of(presets.begin(), presets.end(), [&](const StockingDefinition& p) {
				return _stricmp(p.presetId.c_str(), presetId.c_str()) == 0;
			});
			if (!idExists && !std::filesystem::exists(presetPath, ec)) {
				break;
			}
		}
		newPreset.presetId = presetId;
		newPreset.name = std::format("Preset {}", number);
		newPreset.sourceFile = presetPath.generic_string();
		if (!SaveDefinition(newPreset)) {
			presetStatus = std::format("failed to save preset {}", newPreset.name);
			presetStatusOk = false;
			return;
		}
		if (!newPreset.knitCustomPath.empty()) {
			LoadCustomKnit(newPreset);
		}
		newPreset.dataTexture = CreateDataTexture(newPreset);
		newPreset.dataSnapshot = MakeStockingParams(newPreset, settings.enabled);
		presets.push_back(std::move(newPreset));
		settings.selectedPreset = static_cast<int>(presets.size()) - 1;
		InvalidateGeometryLookupCache();
		presetStatus = std::format("added {}", presets.back().name);
		presetStatusOk = true;
		logger::info("[StockingMaterial] added preset '{}'", presets.back().name);
	};

	auto deleteCurrentPreset = [&]() {
		if (presets.empty()) {
			return;
		}
		const auto& preset = presets[settings.selectedPreset];
		const bool used = std::any_of(definitions.begin(), definitions.end(), [&](const StockingDefinition& equipment) {
			return !equipment.provisional && _stricmp(equipment.presetId.c_str(), preset.presetId.c_str()) == 0;
		});
		if (used) {
			presetStatus = std::format("'{}' is still used by active equipment; unassign it first", preset.name);
			presetStatusOk = false;
			return;
		}
		if (presets.size() <= 1) {
			presetStatus = "cannot delete the last preset";
			presetStatusOk = false;
			return;
		}
		std::error_code ec;
		std::filesystem::remove(preset.sourceFile, ec);
		const std::string removedName = preset.name;
		presets.erase(presets.begin() + settings.selectedPreset);
		settings.selectedPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
		InvalidateGeometryLookupCache();
		presetStatus = std::format("removed {}", removedName);
		presetStatusOk = true;
		logger::info("[StockingMaterial] deleted preset '{}'", removedName);
	};

	auto actorLabel = [&](std::uint32_t a_formID, const std::string& a_name) -> std::string {
		std::string label;
		if (a_formID == kStockingPlayerRefFormID) {
			label = T("feature.stocking_material.actor_player", "Player");
		} else {
			label = a_name.empty() ? T("feature.stocking_material.actor_npc", "NPC") : a_name;
		}
		return std::format("{} ({:08X})", label, a_formID);
	};

	// ------------------------------------------------------------------ target garment
	{
		Util::SectionCard card("##StockingTargetGarment", ICON_TI_CROSSHAIR, T("feature.stocking_material.target_garment", "Scan Equipped Garments"));
		ImGui::PushID("StockingTargetGarment");
		if (Util::Button(T("feature.stocking_material.scan_garments", "Scan equipped garments"))) {
			ScanConsoleSelectedActor();
		}
		ImGui::SameLine();
		if (Util::Button(scanListCollapsed ? T("feature.stocking_material.expand_scan_list", "Expand list") : T("feature.stocking_material.collapse_scan_list", "Collapse list"))) {
			scanListCollapsed = !scanListCollapsed;
		}
		if (!scanStatus.empty()) {
			ImGui::SameLine();
			ImGui::TextDisabled("%s", scanStatus.c_str());
		}
		if (scanActorValid) {
			ImGui::TextDisabled("%s: %s", T("feature.stocking_material.scan_target_actor", "Scan target"), actorLabel(scanActorFormID, scanActorName).c_str());
		} else {
			Util::SettingHint(T("feature.stocking_material.scan_target_actor_hint", "In the console, click the actor you want to scan, then press Scan equipped garments."), false);
		}
		if (!scanListCollapsed) {
			if (scanEntries.empty()) {
				Util::SettingHint(T("feature.stocking_material.target_garment_empty", "Scan the console-selected actor, then select one garment to preview it with the current preset. Use Add to Active Equipment to persist it."), false);
			} else {
				Util::SettingHint(T("feature.stocking_material.target_garment_hint", "Select an equipped garment to preview it with the current preset. Click Add Selected to Active Equipment to make it a persisted active equipment entry. Selecting alone does not add it."), false);
				for (int i = 0; i < static_cast<int>(scanEntries.size()); ++i) {
					const auto& entry = scanEntries[i];
					ImGui::PushID(i);
					const std::string label = std::format("{}  ({} mesh, {} normal)", entry.name, entry.meshCount, entry.normalTextures.size());
					if (ImGui::Selectable(label.c_str(), selectedScanIndex == i)) {
						SelectScanEntry(i);
					}
					ImGui::PopID();
					const std::string displayPath = GetScanEntryDisplayPath(entry);
					ImGui::TextDisabled("    %s", displayPath.c_str());
				}
			}
		}
		if (!targetStatus.empty()) {
			Util::StatusBanner(ICON_TI_ALERT_TRIANGLE, targetStatus.c_str(), ImVec4(1.0f, 0.6f, 0.25f, 1.0f));
		}
		if (!previewTargetTextures.empty()) {
			ImGui::Separator();
			ImGui::TextWrapped("%s: %s", T("feature.stocking_material.preview_target_current", "Preview target"), previewTargetName.c_str());
			ImGui::TextDisabled(T("feature.stocking_material.preview_target_count", "%u BaseColor path(s) in the active target"), static_cast<unsigned>(previewTargetTextures.size()));
			const bool hasProvisional = std::any_of(definitions.begin(), definitions.end(), [](const StockingDefinition& d) {
				return d.provisional;
			});
			ImGui::BeginDisabled(!hasProvisional);
			if (Util::Button(T("feature.stocking_material.add_equipment", "Add to Active Equipment"))) {
				std::string addedPath;
				if (CommitProvisionalTarget(addedPath)) {
					presetStatus = std::format("added equipment {}", std::filesystem::path(addedPath).filename().string());
					presetStatusOk = true;
				} else {
					presetStatus = "failed to add equipment";
					presetStatusOk = false;
				}
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			if (Util::Button(T("feature.stocking_material.clear_target", "Clear Preview"))) {
				ClearPreviewTarget();
			}
		}
		ImGui::PopID();
	}

	settings.selectedPreset = std::clamp(settings.selectedPreset, 0, static_cast<int>(presets.size()) - 1);
	// ------------------------------------------------------------------ active equipment
	{
		Util::SectionCard definitionsCard("##StockingDefinitions", ICON_TI_PALETTE, T("feature.stocking_material.active_equipment", "Active Equipment"));

		ImGui::TextWrapped("%s", status.c_str());
		if (Util::Button(T("feature.stocking_material.reload", "Reload from disk"))) {
			ReloadDefinitions();
			presetStatus.clear();
			bakeStatus.clear();
		}
		Util::SettingHint(T("feature.stocking_material.reload_hint", "Reads equipment JSON files and Presets\\*.json. Each row binds its target actor's 3D targetRoot with a player-scope BaseColor fallback and uses its selected preset."), false);
		Util::SettingHint(T("feature.stocking_material.bake_job_hint", "Bake Texture writes a JSON snapshot of this row's equipment and bound preset to Data\\StockingMaterials\\BakeJobs."), false);

		if (definitions.empty()) {
			ImGui::TextDisabled("%s", T("feature.stocking_material.empty", "No active equipment loaded. Scan equipped garments and add one below."));
		}

		int deleteEquipmentIndex = -1;
		for (int i = 0; i < static_cast<int>(definitions.size()); ++i) {
			if (definitions[i].provisional) {
				continue;
			}
			ImGui::PushID(i);
			const float available = ImGui::GetContentRegionAvail().x;
			const float nameWidth = std::max(120.0f, available - 380.0f);
			const std::string rowLabel = std::format("{}  [{}]", definitions[i].name, actorLabel(definitions[i].targetActorFormID, definitions[i].targetActorName));
			if (ImGui::Selectable(rowLabel.c_str(), settings.selectedDefinition == i, 0, ImVec2(nameWidth, ImGui::GetFrameHeight()))) {
				settings.selectedDefinition = i;
			}
			ImGui::SameLine();
			const StockingDefinition* boundPreset = FindPreset(definitions[i].presetId);
			ImGui::SetNextItemWidth(150.0f);
			if (ImGui::BeginCombo("##equipmentPreset", boundPreset ? boundPreset->name.c_str() : "(none)")) {
				for (int p = 0; p < static_cast<int>(presets.size()); ++p) {
					const bool selected = boundPreset && _stricmp(boundPreset->presetId.c_str(), presets[p].presetId.c_str()) == 0;
					if (ImGui::Selectable(presets[p].name.c_str(), selected)) {
						definitions[i].presetId = presets[p].presetId;
						SaveDefinition(definitions[i]);
						InvalidateGeometryLookupCache();
					}
					if (selected) {
						ImGui::SetItemDefaultFocus();
					}
				}
				ImGui::EndCombo();
			}
			ImGui::SameLine();
			if (Util::Button(T("feature.stocking_material.delete_equipment", "Delete"))) {
				deleteEquipmentIndex = i;
			}
			ImGui::SameLine();
			ImGui::BeginDisabled(boundPreset == nullptr);
			if (Util::Button(T("feature.stocking_material.bake_texture", "Bake Texture"))) {
				if (boundPreset) {
					std::string jobPath;
					if (WriteBakeJob(definitions[i], *boundPreset, jobPath)) {
						bakeStatus = std::format("{} {}", T("feature.stocking_material.bake_snapshot_saved", "Bake snapshot saved:"), jobPath);
						bakeStatusOk = true;
					} else {
						bakeStatus = T("feature.stocking_material.bake_snapshot_failed", "Bake snapshot failed: could not write the job file.");
						bakeStatusOk = false;
					}
				}
			}
			ImGui::EndDisabled();
			ImGui::PopID();
		}
		if (deleteEquipmentIndex >= 0) {
			std::error_code ec;
			if (!definitions[deleteEquipmentIndex].sourceFile.empty()) {
				std::filesystem::remove(definitions[deleteEquipmentIndex].sourceFile, ec);
			}
			definitions.erase(definitions.begin() + deleteEquipmentIndex);
			byTexture.clear();
			for (std::size_t i = 0; i < definitions.size(); ++i) {
				for (const auto& texture : definitions[i].textures) {
					byTexture.try_emplace(texture, i);
				}
			}
			loadedDefinitions = !definitions.empty();
			if (!definitions.empty()) {
				settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
			}
			InvalidateBindingRenderPasses();
		}
		if (!bakeStatus.empty()) {
			Util::StatusBanner(bakeStatusOk ? ICON_TI_CHECK : ICON_TI_ALERT_TRIANGLE, bakeStatus.c_str(),
				bakeStatusOk ? ImVec4(0.2f, 0.8f, 0.2f, 1.0f) : ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
		}
		if (definitions.empty()) {
			settings.selectedDefinition = 0;
		} else {
			settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
		}
	}

	// ------------------------------------------------------------------ presets
	{
		Util::SectionCard presetsCard("##StockingPresets", ICON_TI_PALETTE, T("feature.stocking_material.presets", "Presets"));
		if (presets.empty()) {
			ImGui::TextDisabled("%s", T("feature.stocking_material.presets_empty", "No presets loaded."));
		} else {
			for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
				ImGui::PushID(i);
				const bool selected = settings.selectedPreset == i;
				if (selected) {
					ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
				}
				if (Util::Button(presets[i].name.c_str())) {
					settings.selectedPreset = i;
				}
				if (selected) {
					ImGui::PopStyleColor();
				}
				ImGui::PopID();
				if (i + 1 < static_cast<int>(presets.size()) && (i + 1) % 4 != 0) {
					ImGui::SameLine();
				}
			}
			ImGui::PushID("StockingPresetActions");
			if (Util::Button(T("feature.stocking_material.add_preset", "+ Add Preset"))) {
				addPreset();
			}
			ImGui::SameLine();
			if (Util::Button(T("feature.stocking_material.delete_preset", "Delete Current Preset"))) {
				deleteCurrentPreset();
			}
			ImGui::SameLine();
			if (Util::Button(T("feature.stocking_material.update_preset", "Update"))) {
				const auto& preset = presets[settings.selectedPreset];
				if (SaveDefinition(preset)) {
					InvalidateGeometryLookupCache();
					presetStatus = std::format("updated {}", preset.name);
					presetStatusOk = true;
					logger::info("[StockingMaterial] updated preset '{}'", preset.name);
				} else {
					presetStatus = std::format("failed to update {}", preset.name);
					presetStatusOk = false;
				}
			}
			ImGui::PopID();
		}
		if (!presetStatus.empty()) {
			Util::StatusBanner(presetStatusOk ? ICON_TI_CHECK : ICON_TI_ALERT_TRIANGLE, presetStatus.c_str(),
				presetStatusOk ? ImVec4(0.2f, 0.8f, 0.2f, 1.0f) : ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
		}
	}

	StockingDefinition& def = presets[settings.selectedPreset];

	// ------------------------------------------------------------------ runtime shader
	{
		Util::SectionCard card("##StockingRuntime", ICON_TI_SUN, T("feature.stocking_material.section_runtime", "Runtime Shader"));
		Util::SettingHint(T("feature.stocking_material.section_runtime_hint", "These values remain in the CS shader at runtime; they are not baked."), false);
		drawRuntimeShader(def);
	}

	// ------------------------------------------------------------------ bake: BaseColor
	{
		Util::SectionCard card("##StockingBakeBaseColor", ICON_TI_PALETTE, T("feature.stocking_material.section_bake_basecolor", "Bake → BaseColor"));
		Util::SettingHint(T("feature.stocking_material.section_bake_basecolor_hint", "Final material: these values are baked into BaseColor. Tint uses the Multiply colour model."), false);
		Util::SettingColumns columns("##StockingBakeBaseColorColumns");

		const char* coverageLabel = T("feature.stocking_material.tint_coverage", "Coverage");
		Util::FitNextItemWithLabel(coverageLabel);
		ImGui::SliderFloat(coverageLabel, &def.tintOverride, 0.0f, 1.0f, "%.2f");

		const char* alphaDrivenLabel = T("feature.stocking_material.alpha_driven_tint", "Alpha Driven Tint");
		Util::FitNextItemWithLabel(alphaDrivenLabel);
		ImGui::SliderFloat(alphaDrivenLabel, &def.alphaDrivenTint, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.alpha_driven_tint_hint", "Uses the original texture alpha as a secondary Coverage multiplier: transparent areas are recoloured less, opaque areas fully. Only affects colour, never opacity; Coverage=0 still disables it."), false);

		const char* hueLabel = T("feature.stocking_material.tint_hue", "Hue");
		Util::FitNextItemWithLabel(hueLabel);
		ImGui::SliderFloat(hueLabel, &def.tintHue, 0.0f, 1.0f, "%.2f");

		columns.Next();

		const char* saturationLabel = T("feature.stocking_material.tint_saturation", "Saturation");
		Util::FitNextItemWithLabel(saturationLabel);
		ImGui::SliderFloat(saturationLabel, &def.tintSaturation, 0.0f, 1.0f, "%.2f");

		const char* colourValueLabel = T("feature.stocking_material.tint_color_value", "Brightness");
		Util::FitNextItemWithLabel(colourValueLabel);
		ImGui::SliderFloat(colourValueLabel, &def.tintColorValue, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.tint_color_value_hint", "HSB brightness of the tint colour: 0 = black, 1 = full. Coverage decides whether the colour is applied."), false);

		columns.Next();

		const char* aoLabel = T("feature.stocking_material.ao_strength", "AO Strength");
		Util::FitNextItemWithLabel(aoLabel);
		ImGui::SliderFloat(aoLabel, &def.aoStrength, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.ao_hint", "AO strength; final material bakes it into BaseColor (no runtime AO final overlay is kept)."), false);

		const char* transparencyLabel = T("feature.stocking_material.transparency", "Transparency");
		Util::FitNextItemWithLabel(transparencyLabel);
		ImGui::SliderFloat(transparencyLabel, &def.transparency, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.transparency_hint", "Multiplies opacity linearly: 0 = unchanged, 1 = fully transparent. Never raises opacity. Also becomes the alpha source for Alpha Driven Tint; independent of Coverage."), false);

		const char* overallOpacityLabel = T("feature.stocking_material.overall_opacity", "Overall Opacity");
		Util::FitNextItemWithLabel(overallOpacityLabel);
		ImGui::SliderFloat(overallOpacityLabel, &def.overallOpacity, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.overall_opacity_hint", "Multiplies the transparency amount (1-alpha) after Transparency: 1 = unchanged, 0 = 3x transparency (e.g. alpha 0.90 -> 0.70, 0.70 -> 0.10). Independent of Coverage and of the Alpha Driven Tint source."), false);
	}

	// ------------------------------------------------------------------ bake: Normal
	{
		Util::SectionCard card("##StockingBakeNormal", ICON_TI_REFRESH, T("feature.stocking_material.section_bake_normal", "Bake → Normal"));
		Util::SettingHint(T("feature.stocking_material.section_bake_normal_hint", "Final material: these values are baked into the fused Normal map (with the selected custom normal)."), false);
		Util::SettingColumns columns("##StockingBakeNormalColumns");

		const char* normalLabel = T("feature.stocking_material.normal_strength", "Normal Map Strength");
		Util::FitNextItemWithLabel(normalLabel);
		ImGui::SliderFloat(normalLabel, &def.normalStrength, 0.0f, 1.0f, "%.2f");

		const char* strengthLabel = T("feature.stocking_material.knit_strength", "Weave Normal Strength");
		Util::FitNextItemWithLabel(strengthLabel);
		ImGui::SliderFloat(strengthLabel, &def.knitStrength, 0.0f, 1.0f, "%.2f");

		columns.Next();

		const std::filesystem::path folder = kKnitCustomFolder;
		const std::filesystem::path current = def.knitCustomPath.empty() ? folder : std::filesystem::path(Utf8ToWide(def.knitCustomPath));
		const std::string currentName = WideToUtf8(current.filename().wstring());
		ImGui::TextDisabled("%s", T("feature.stocking_material.knit_folder", "Data\\Shaders\\Stocking\\Custom"));
		if (ImGui::BeginCombo("##StockingKnitCustom", currentName.empty() ? "<none>" : currentName.c_str())) {
			for (const auto& file : customNormals) {
				const bool selected = file == currentName;
				if (ImGui::Selectable(file.c_str(), selected)) {
					def.knitCustomPath = "Data/Shaders/Stocking/Custom/" + file;
					LoadCustomKnit(def);
				}
				if (selected) {
					ImGui::SetItemDefaultFocus();
				}
			}
			ImGui::EndCombo();
		}
		if (Util::Button(T("feature.stocking_material.knit_rescan", "Rescan folder"))) {
			RefreshCustomNormals();
		}

		columns.Next();

		const char* scaleLabel = T("feature.stocking_material.knit_scale", "UV Tiling");
		Util::FitNextItemWithLabel(scaleLabel);
		ImGui::SliderFloat(scaleLabel, &def.knitScale, 0.01f, 10.0f, "%.3f");

		const char* rotationLabel = T("feature.stocking_material.knit_rotation", "Weave Rotation");
		Util::FitNextItemWithLabel(rotationLabel);
		ImGui::SliderFloat(rotationLabel, &def.knitRotation, -180.0f, 180.0f, "%.0f°");

		const char* targetLabel = T("feature.stocking_material.knit_target_std", "Normal Target Strength");
		Util::FitNextItemWithLabel(targetLabel);
		ImGui::SliderFloat(targetLabel, &def.knitTargetStd, 0.02f, 1.0f, "%.3f");
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			LoadCustomKnit(def);
		}

		if (ImGui::Checkbox(T("feature.stocking_material.knit_flip_y", "Flip Y (OpenGL normals)"), &def.knitFlipY)) {
			LoadCustomKnit(def);
		}
	}

	// ------------------------------------------------------------------ save
	{
		Util::SectionCard card("##StockingSave", ICON_TI_DEVICE_FLOPPY, T("feature.stocking_material.save", "Save"));
		if (Util::Button(T("feature.stocking_material.save_button", "Save preset"))) {
			const bool ok = SaveDefinition(def);
			saveStatus = ok ? std::format("saved {}", std::filesystem::path(def.sourceFile).filename().string()) : "save FAILED";
			saveStatusOk = ok;
		}
		if (!saveStatus.empty()) {
			Util::StatusBanner(saveStatusOk ? ICON_TI_CHECK : ICON_TI_ALERT_TRIANGLE, saveStatus.c_str(),
				saveStatusOk ? ImVec4(0.2f, 0.8f, 0.2f, 1.0f) : ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
		}
	}
}
void StockingMaterial::DrawDebugSection()
{
	if (settings.bakedShader) {
		return;
	}
	Util::DebugSection section;
	if (!section) {
		return;
	}
	if (Util::Button(T(TKEY("scan"), "Scan equipped garments"))) {
		ScanConsoleSelectedActor();
	}
	if (!scanStatus.empty()) {
		ImGui::SameLine();
		ImGui::TextDisabled("%s", scanStatus.c_str());
	}
	section.Hint(T(TKEY("scan_hint"), "Read-only list of equipped garment subtrees with one representative BaseColor path and its Normal count."));
	for (const auto& entry : scanEntries) {
		ImGui::BulletText(T(TKEY("scan_mesh"), "%s (%u mesh)"), entry.name.c_str(), entry.meshCount);
		const std::string displayPath = GetScanEntryDisplayPath(entry);
		ImGui::TextDisabled("    %s", displayPath.c_str());
	}
}
