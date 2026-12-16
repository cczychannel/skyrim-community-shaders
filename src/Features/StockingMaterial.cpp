#include "StockingMaterial.h"

#include "Globals.h"
#include "Hooks.h"
#include "IconsTabler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Stocking/BSLightingShaderMaterialStocking.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/UI.h"
#include "Utils/DebugSection.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>

#define I18N_KEY_PREFIX "feature.stocking_material."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	StockingMaterial::Settings,
	selectedDefinition,
	previewMode)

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

	std::string MakeMarkerFileName(const std::string& a_normalizedPath)
	{
		const std::string stem = SanitizeFileComponent(std::filesystem::path(a_normalizedPath).stem().string(), "basecolor");
		return std::format("{}_{:016X}.txt", stem, Fnv1a64(a_normalizedPath));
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
		a_target.tintMode = a_source.tintMode;
		a_target.tintKeepShading = a_source.tintKeepShading;
		a_target.tintSpecularTint = a_source.tintSpecularTint;
		a_target.tintThickness = a_source.tintThickness;
		a_target.emission = a_source.emission;
		a_target.transparency = a_source.transparency;
		a_target.overallOpacity = a_source.overallOpacity;
		a_target.aoStrength = a_source.aoStrength;
		a_target.knitScale = a_source.knitScale;
		a_target.knitRotation = a_source.knitRotation;
		a_target.knitCustomPath = a_source.knitCustomPath;
		a_target.knitTargetStd = a_source.knitTargetStd;
		a_target.knitFlipY = a_source.knitFlipY;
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
		HRESULT hr = isDds
		                ? DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, a_source)
		                : DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, a_source);
		if (FAILED(hr)) {
			// Files are frequently mislabelled (.jpg that is really DDS and vice versa).
			DirectX::ScratchImage retry;
			const HRESULT hr2 = isDds
			                        ? DirectX::LoadFromWICFile(a_path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, retry)
			                        : DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, retry);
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
			if (!feature.loaded || !feature.loadedDefinitions) {
				return renderPasses;
			}

			if (feature.shaderHijackTest.load(std::memory_order_relaxed)) {
				auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);
				const bool alreadyStocking = IsStockingMaterial(a_property->material);
				if (!alreadyStocking && !feature.IsShaderHijackMaterial(base)) {
					return renderPasses;
				}
				if (!alreadyStocking && feature.hijackLogged.insert(base).second) {
					const bool isPbr = IsMaterialOfType<BSLightingShaderMaterialPBR>(base);
					const auto* def = feature.FindDefinition(base);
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

	std::array<float, 32> MakeStockingParams(const StockingDefinition& a_definition, bool a_previewActive)
	{
		return {
			a_definition.glossiness, a_definition.specularMult, a_definition.anisotropy, a_definition.fineWeight,
			a_definition.normalStrength, a_definition.fiberRotation, a_definition.knitStrength, a_definition.knitShading,
			a_definition.tintHue, a_definition.tintSaturation, a_definition.tintOverride, a_definition.alphaDrivenTint,
			a_definition.tintMode, a_definition.tintKeepShading, a_definition.tintSpecularTint, a_definition.tintThickness,
			a_definition.aoStrength, a_definition.tintColorValue, a_definition.emission, a_definition.transparency,
			a_definition.knitScale, a_definition.knitRotation, a_definition.overallOpacity, 0.0f,
			a_definition.highlightHue, a_previewActive ? 1.0f : 0.0f, 0.0f, 0.0f,
			0.0f, 0.0f, 0.0f, 0.0f
		};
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
						if (name && *name) {
							const bool seen = std::any_of(a_entry.textures.begin(), a_entry.textures.end(), [name](const std::string& a_existing) {
								return _stricmp(a_existing.c_str(), name) == 0;
							});
							if (!seen) {
								a_entry.textures.emplace_back(name);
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

	struct BSStockingShader_SetupGeometry
	{
		static void thunk(RE::BSLightingShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_renderFlags)
		{
			auto& feature = globals::features::stockingMaterial;
			if (feature.loaded && feature.loadedDefinitions && a_pass && a_pass->shaderProperty) {
				if (auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(a_pass->shaderProperty);
					property && property->material) {
					auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(property->material);
					if (IsStockingMaterial(property->material) || feature.IsShaderHijackMaterial(base)) {
						if (const auto* def = feature.FindDefinition(base)) {
						if (def->dataTexture) {
							ID3D11ShaderResourceView* srv = def->dataTexture->srv.get();
							globals::d3d::context->PSSetShaderResources(104, 1, &srv);
						}

						const Texture2D* knit = def->knitCustom ? def->knitCustom.get() : feature.knitNeutral.get();
						if (knit) {
							ID3D11ShaderResourceView* knitSrv = knit->srv.get();
							globals::d3d::context->PSSetShaderResources(107, 1, &knitSrv);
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
			if (a_material && (IsStockingMaterial(a_material) || feature.IsShaderHijackMaterial(a_material))) {
				SetupStockingMaterialConstants(a_shader, a_material);
				return;
			}
			func(a_shader, a_material);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void StockingMaterial::BeginRenderPass(const RE::BSRenderPass* a_pass)
{
	g_stockingRenderPass = false;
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
		if (IsStockingMaterial(property->material) || feature.IsShaderHijackMaterial(base)) {
			g_stockingRenderPass = true;
		}
	}
}

void StockingMaterial::EndRenderPass()
{
	g_stockingRenderPass = false;
}

bool StockingMaterial::IsStockingRenderPassActive()
{
	return g_stockingRenderPass;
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
	logger::info("[StockingMaterial] hooks installed");
}

void StockingMaterial::LoadSettings(json& o_json)
{
	settings = o_json;
	previewActive = settings.previewMode;
	if (!definitions.empty()) {
		settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
		RebuildDataTextures();
	}
}

void StockingMaterial::SaveSettings(json& o_json)
{
	settings.previewMode = previewActive;
	if (!definitions.empty()) {
		settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
	}
	o_json = settings;
}

void StockingMaterial::RestoreDefaultSettings()
{
	settings = {};
	previewActive = true;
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
			def.textures = config.value("textures", std::vector<std::string>{});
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
			def.tintMode = config.value("tintMode", def.tintMode);
			def.tintKeepShading = config.value("tintKeepShading", def.tintKeepShading);
			def.tintSpecularTint = config.value("tintSpecularTint", def.tintSpecularTint);
			def.tintThickness = config.value("tintThickness", def.tintThickness);
			def.emission = std::max(config.value("emission", def.emission), 0.0f);
			def.transparency = std::clamp(config.value("transparency", def.transparency), 0.0f, 1.0f);
			def.overallOpacity = std::clamp(config.value("overallOpacity", def.overallOpacity), 0.0f, 1.0f);

			for (auto& texture : def.textures) {
				texture = NormalizeTexturePath(texture);
			}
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

	const auto values = MakeStockingParams(a_definition, previewActive);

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
	for (auto& def : definitions) {
		def.dataTexture = CreateDataTexture(def);
		def.dataSnapshot = MakeStockingParams(def, previewActive);
	}
}

bool StockingMaterial::ReloadDefinitions()
{
	LoadDefinitions();
	for (auto& def : definitions) {
		if (!def.knitCustomPath.empty()) {
			LoadCustomKnit(def);
		}
	}
	RebuildDataTextures();
	return loadedDefinitions;
}

const StockingDefinition* StockingMaterial::FindDefinition(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!a_material || !a_material->diffuseTexture) {
		return nullptr;
	}
	const char* name = a_material->diffuseTexture->name.c_str();
	if (!name || !*name) {
		return nullptr;
	}
	const std::string normalized = NormalizeTexturePath(name);
	// Each equipped material always resolves its own definition. Selecting a preview
	// target only chooses which definition is edited/exported; it must not turn other
	// outfits' shaders on or off (that cached pass state cannot be undone reliably).
	const auto it = byTexture.find(normalized);
	return it != byTexture.end() ? &definitions[it->second] : nullptr;
}

bool StockingMaterial::IsShaderHijackMaterial(const RE::BSLightingShaderMaterialBase* a_material) const
{
	if (!shaderHijackTest.load(std::memory_order_relaxed) || !a_material) {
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
	return FindDefinition(a_material) != nullptr;
}

bool StockingMaterial::EnsureStockingMaterial(RE::BSLightingShaderProperty* a_property)
{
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

void StockingMaterial::ScanEquippedGarments()
{
	scanEntries.clear();
	scanStatus.clear();
	targetStatus.clear();
	selectedScanIndex = -1;

	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* root = player ? player->Get3D() : nullptr;
	auto* rootNode = root ? root->AsNode() : nullptr;
	if (!rootNode) {
		scanStatus = "no player 3D";
		logger::warn("[StockingMaterial] scan: player 3D missing");
		return;
	}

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

	logger::info("[StockingMaterial] scan: {} garment subtree(s)", scanEntries.size());
	for (std::size_t i = 0; i < scanEntries.size(); ++i) {
		const auto& entry = scanEntries[i];
		logger::info("[StockingMaterial] scan [{}] '{}' meshes={} texture='{}'", i, entry.name, entry.meshCount, entry.texture);
		for (const auto& texture : entry.textures) {
			logger::info("[StockingMaterial] scan     tex '{}'", texture);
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
	if (!definitions.empty()) {
		const int current = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
		CopyDefinitionParameters(definitions[current], newDef);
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
	newDef.textures = std::move(textures);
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
	definitions[index].dataSnapshot = MakeStockingParams(definitions[index], previewActive);
	if (!definitions[index].knitCustomPath.empty()) {
		LoadCustomKnit(definitions[index]);
	}
	logger::info("[StockingMaterial] created target preset '{}' at '{}'", definitions[index].name, definitions[index].sourceFile);
	return index;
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

	auto definitionMatches = [&](const StockingDefinition& a_definition) {
		for (const auto& texture : a_definition.textures) {
			if (entryTextures.find(NormalizeTexturePath(texture)) != entryTextures.end()) {
				return true;
			}
		}
		return false;
	};

	int chosen = -1;
	if (!definitions.empty()) {
		const int current = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);
		if (definitionMatches(definitions[current])) {
			chosen = current;
		} else {
			for (int i = 0; i < static_cast<int>(definitions.size()); ++i) {
				if (definitionMatches(definitions[i])) {
					chosen = i;
					break;
				}
			}
		}
	}
	std::unordered_set<std::string> targetTextures;
	if (chosen < 0) {
		// Any scanned target is selectable. If no loaded definition owns its BaseColor,
		// create a new target preset by copying the current definition's parameters.
		previewActive = true;
		settings.previewMode = true;
		chosen = CreateTargetDefinition(entry, entryTextures);
		if (chosen < 0) {
			targetStatus = T("feature.stocking_material.target_preset_failed", "Could not create a target preset for this garment.");
			return;
		}
		targetTextures = entryTextures;
	} else {
		std::unordered_set<std::string> definitionTextures;
		for (const auto& texture : definitions[chosen].textures) {
			definitionTextures.insert(NormalizeTexturePath(texture));
		}
		for (const auto& texture : entryTextures) {
			if (definitionTextures.find(texture) != definitionTextures.end()) {
				targetTextures.insert(texture);
			}
		}
		if (targetTextures.empty()) {
			targetStatus = T("feature.stocking_material.target_preset_failed", "Could not create a target preset for this garment.");
			return;
		}
	}

	selectedScanIndex = a_index;
	previewTargetName = entry.name;
	previewTargetTextures = std::move(targetTextures);
	settings.selectedDefinition = chosen;
	previewActive = true;
	settings.previewMode = true;
	targetStatus.clear();
	logger::info("[StockingMaterial] preview target '{}': {} BaseColor path(s), definition '{}'",
		previewTargetName, previewTargetTextures.size(), definitions[chosen].name);
}

void StockingMaterial::ClearPreviewTarget()
{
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

bool StockingMaterial::ExportBaseColorMarkers(const std::string& a_label, const std::vector<std::string>& a_textures, std::string& a_outDirectory, std::size_t& a_outCount) const
{
	a_outDirectory.clear();
	a_outCount = 0;

	const std::filesystem::path folder = std::filesystem::path("Data") / "StockingMaterials" / "Installed";
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	if (ec) {
		logger::error("[StockingMaterial] marker directory creation failed: {}", ec.message());
		return false;
	}

	std::unordered_set<std::string> seen;
	for (const auto& texture : a_textures) {
		const std::string normalized = NormalizeTexturePath(texture);
		if (normalized.empty() || !seen.insert(normalized).second) {
			continue;
		}

		const std::filesystem::path markerPath = folder / MakeMarkerFileName(normalized);
		std::ofstream out(markerPath, std::ios::binary | std::ios::trunc);
		if (!out) {
			logger::error("[StockingMaterial] marker write failed: {}", markerPath.string());
			return false;
		}
		out << normalized << "\n";
		if (!out) {
			logger::error("[StockingMaterial] marker write failed: {}", markerPath.string());
			return false;
		}
		++a_outCount;
	}

	a_outDirectory = folder.generic_string();
	logger::info("[StockingMaterial] exported {} BaseColor marker(s) for '{}' to '{}'", a_outCount, a_label, a_outDirectory);
	return a_outCount > 0;
}

bool StockingMaterial::ExportMaterialAsset(const StockingDefinition& a_definition, const std::string& a_label, const std::vector<std::string>& a_textures, bool a_texturesExported, std::string& a_outPath) const
{
	a_outPath.clear();

	std::vector<std::string> baseColors;
	std::unordered_set<std::string> seen;
	for (const auto& texture : a_textures) {
		const std::string normalized = NormalizeTexturePath(texture);
		if (!normalized.empty() && seen.insert(normalized).second) {
			baseColors.push_back(normalized);
		}
	}
	if (baseColors.empty()) {
		return false;
	}
	std::sort(baseColors.begin(), baseColors.end());

	const std::string label = a_label.empty() ? a_definition.name : a_label;
	std::string seed = label;
	for (const auto& baseColor : baseColors) {
		seed += "|" + baseColor;
	}
	const std::string id = std::format("{}_{:016X}", SanitizeFileComponent(label, "material"), Fnv1a64(seed));

	const std::filesystem::path folder = std::filesystem::path("Data") / "StockingMaterials" / "Installed" / "Materials";
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	if (ec) {
		logger::error("[StockingMaterial] material asset directory creation failed: {}", ec.message());
		return false;
	}

	json preview;
	preview["normalStrength"] = a_definition.normalStrength;
	preview["knitStrength"] = a_definition.knitStrength;
	preview["knitShading"] = a_definition.knitShading;
	preview["knitScale"] = a_definition.knitScale;
	preview["knitRotation"] = a_definition.knitRotation;
	preview["knitCustomPath"] = a_definition.knitCustomPath;
	preview["knitTargetStd"] = a_definition.knitTargetStd;
	preview["knitFlipY"] = a_definition.knitFlipY;
	preview["tintMode"] = a_definition.tintMode;
	preview["tintOverride"] = a_definition.tintOverride;
	preview["alphaDrivenTint"] = std::clamp(a_definition.alphaDrivenTint, 0.0f, 1.0f);
	preview["tintHue"] = a_definition.tintHue;
	preview["tintSaturation"] = std::clamp(a_definition.tintSaturation, 0.0f, 1.0f);
	preview["tintColorValue"] = std::clamp(a_definition.tintColorValue, 0.0f, 1.0f);
	preview["tintKeepShading"] = a_definition.tintKeepShading;
	preview["aoStrength"] = std::clamp(a_definition.aoStrength, 0.0f, 1.0f);
	preview["emission"] = a_definition.emission;
	preview["transparency"] = std::clamp(a_definition.transparency, 0.0f, 1.0f);
	preview["overallOpacity"] = std::clamp(a_definition.overallOpacity, 0.0f, 1.0f);

	json runtime;
	runtime["glossiness"] = a_definition.glossiness;
	runtime["specularMult"] = a_definition.specularMult;
	runtime["anisotropy"] = a_definition.anisotropy;
	runtime["fineWeight"] = a_definition.fineWeight;
	runtime["fiberRotation"] = a_definition.fiberRotation;
	runtime["tintSpecularTint"] = a_definition.tintSpecularTint;
	runtime["highlightHue"] = std::clamp(a_definition.highlightHue, 0.0f, 1.0f);
	runtime["tintThickness"] = a_definition.tintThickness;

	std::vector<std::string> markerFiles;
	markerFiles.reserve(baseColors.size());
	for (const auto& baseColor : baseColors) {
		markerFiles.push_back(MakeMarkerFileName(baseColor));
	}

	json asset;
	asset["formatVersion"] = 1;
	asset["id"] = id;
	asset["name"] = a_definition.name;
	asset["label"] = label;
	asset["sourceDefinition"] = std::filesystem::path(a_definition.sourceFile).filename().string();
	asset["baseColors"] = baseColors;
	asset["markers"] = markerFiles;
	asset["texturesExported"] = a_texturesExported;
	asset["preview"] = preview;
	asset["runtime"] = runtime;

	const std::filesystem::path assetPath = folder / (id + ".json");
	std::ofstream out(assetPath, std::ios::binary | std::ios::trunc);
	if (!out) {
		logger::error("[StockingMaterial] material asset write failed: {}", assetPath.string());
		return false;
	}
	out << asset.dump(2) << "\n";
	if (!out) {
		logger::error("[StockingMaterial] material asset write failed: {}", assetPath.string());
		return false;
	}

	a_outPath = assetPath.generic_string();
	logger::info("[StockingMaterial] exported material asset '{}' to '{}'", id, a_outPath);
	return true;
}

bool StockingMaterial::SaveDefinition(const StockingDefinition& a_definition) const
{
	json config;
	config["name"] = a_definition.name;
	config["textures"] = a_definition.textures;
	config["glossiness"] = a_definition.glossiness;
	config["specularMult"] = a_definition.specularMult;
	config["anisotropy"] = a_definition.anisotropy;
	config["fineWeight"] = a_definition.fineWeight;
	config["normalStrength"] = a_definition.normalStrength;
	config["fiberRotation"] = a_definition.fiberRotation;
	config["knitStrength"] = a_definition.knitStrength;
	config["knitShading"] = a_definition.knitShading;
	config["knitScale"] = a_definition.knitScale;
	config["knitRotation"] = a_definition.knitRotation;
	config["knitCustomPath"] = a_definition.knitCustomPath;
	config["knitTargetStd"] = a_definition.knitTargetStd;
	config["knitFlipY"] = a_definition.knitFlipY;
	config["aoStrength"] = std::clamp(a_definition.aoStrength, 0.0f, 1.0f);
	config["hsb01"] = true;
	config["tintHue"] = a_definition.tintHue;
	config["highlightHue"] = std::clamp(a_definition.highlightHue, 0.0f, 1.0f);
	config["tintSaturation"] = std::clamp(a_definition.tintSaturation, 0.0f, 1.0f);
	config["tintOverride"] = a_definition.tintOverride;
	config["alphaDrivenTint"] = std::clamp(a_definition.alphaDrivenTint, 0.0f, 1.0f);
	config["tintColorValue"] = std::clamp(a_definition.tintColorValue, 0.0f, 1.0f);
	config["tintMode"] = a_definition.tintMode;
	config["tintKeepShading"] = a_definition.tintKeepShading;
	config["tintSpecularTint"] = a_definition.tintSpecularTint;
	config["tintThickness"] = a_definition.tintThickness;
	config["emission"] = a_definition.emission;
	config["transparency"] = std::clamp(a_definition.transparency, 0.0f, 1.0f);
	config["overallOpacity"] = std::clamp(a_definition.overallOpacity, 0.0f, 1.0f);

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

void StockingMaterial::DrawSettings()
{
	if (!customNormalsScanned) {
		RefreshCustomNormals();
	}

	Util::SectionCard definitionsCard("##StockingDefinitions", ICON_TI_PALETTE, T("feature.stocking_material.definitions", "Material Definitions"));

	ImGui::TextWrapped("%s", status.c_str());
	if (Util::Button(T("feature.stocking_material.reload", "Reload from disk"))) {
		ReloadDefinitions();
	}
	Util::SettingHint(T("feature.stocking_material.reload_hint", "Reads Data\\StockingMaterials\\*.json. Each definition matches one or more diffuse texture paths."), false);

	if (definitions.empty()) {
		ImGui::TextDisabled("%s", T("feature.stocking_material.empty", "No definitions loaded."));
		return;
	}

	for (int i = 0; i < static_cast<int>(definitions.size()); ++i) {
		ImGui::PushID(i);
		if (Util::TableRowSelectable(definitions[i].name.c_str(), settings.selectedDefinition == i, 0)) {
			settings.selectedDefinition = i;
		}
		ImGui::PopID();
	}
	settings.selectedDefinition = std::clamp(settings.selectedDefinition, 0, static_cast<int>(definitions.size()) - 1);

	// ------------------------------------------------------------------ target garment
	{
		Util::SectionCard card("##StockingTargetGarment", ICON_TI_CROSSHAIR, T("feature.stocking_material.target_garment", "Target Garment"));
		ImGui::PushID("StockingTargetGarment");
		if (Util::Button(T("feature.stocking_material.scan_garments", "Scan equipped garments"))) {
			ScanEquippedGarments();
		}
		if (!scanStatus.empty()) {
			ImGui::SameLine();
			ImGui::TextDisabled("%s", scanStatus.c_str());
		}
		if (scanEntries.empty()) {
			Util::SettingHint(T("feature.stocking_material.target_garment_empty", "Scan equipped garments, then select one to start previewing it with the current definition's sliders."), false);
		} else {
			Util::SettingHint(T("feature.stocking_material.target_garment_hint", "Selecting any equipped garment makes it the edit/export target. When no definition contains its BaseColor, a new target preset is created from the current parameters. Each definition is its own preset; other equipped outfits keep their own definitions."), false);
			for (int i = 0; i < static_cast<int>(scanEntries.size()); ++i) {
				const auto& entry = scanEntries[i];
				ImGui::PushID(i);
				const std::string label = std::format("{}  ({} mesh)", entry.name, entry.meshCount);
				if (ImGui::Selectable(label.c_str(), selectedScanIndex == i)) {
					SelectScanEntry(i);
				}
				ImGui::PopID();
				const std::string displayPath = GetScanEntryDisplayPath(entry);
				ImGui::TextDisabled("    %s", displayPath.c_str());
			}
		}
		if (!targetStatus.empty()) {
			Util::StatusBanner(ICON_TI_ALERT_TRIANGLE, targetStatus.c_str(), ImVec4(1.0f, 0.6f, 0.25f, 1.0f));
		}
		if (!previewTargetTextures.empty()) {
			ImGui::Separator();
			ImGui::TextWrapped("%s: %s", T("feature.stocking_material.preview_target_current", "Preview target"), previewTargetName.c_str());
			ImGui::TextDisabled(T("feature.stocking_material.preview_target_count", "%u BaseColor path(s) in the active target"), static_cast<unsigned>(previewTargetTextures.size()));
			if (Util::Button(T("feature.stocking_material.clear_target", "Clear Target"))) {
				ClearPreviewTarget();
			}
		}
		ImGui::PopID();
	}

	StockingDefinition& def = definitions[settings.selectedDefinition];
	ImGui::TextDisabled("%s", def.textures.empty() ? "" : def.textures.front().c_str());

	auto runExport = [&](bool a_exportTextures) {
		std::vector<std::string> textures;
		std::string label;
		if (!previewTargetTextures.empty()) {
			textures.reserve(previewTargetTextures.size());
			for (const auto& texture : previewTargetTextures) {
				textures.push_back(texture);
			}
			std::sort(textures.begin(), textures.end());
			label = previewTargetName;
		} else {
			textures = def.textures;
			label = def.name;
		}
		std::string outDir;
		std::size_t markerCount = 0;
		const bool markersOk = ExportBaseColorMarkers(label, textures, outDir, markerCount);
		std::string assetPath;
		// Texture baking is not implemented yet; both actions always refresh markers + parameters.
		const bool assetOk = markersOk && ExportMaterialAsset(def, label, textures, false, assetPath);
		if (markersOk && assetOk) {
			exportStatus = a_exportTextures
			    ? std::format("Exported {} BaseColor marker(s) + material {}; texture baking is not implemented yet", markerCount, std::filesystem::path(assetPath).filename().string())
			    : std::format("Exported {} BaseColor marker(s) + material {} for '{}'", markerCount, std::filesystem::path(assetPath).filename().string(), label);
			exportStatusOk = true;
			exportStatusPending = a_exportTextures;
			logger::info("[StockingMaterial] {}: {} marker(s), material '{}'", a_exportTextures ? "export textures (bake pending)" : "export marker + parameters", markerCount, assetPath);
		} else {
			exportStatus = "BaseColor marker / material asset export FAILED";
			exportStatusOk = false;
			exportStatusPending = false;
		}
	};
	auto drawExportStatus = [&]() {
		if (!exportStatus.empty()) {
			const ImVec4 color = !exportStatusOk ? ImVec4(1.0f, 0.35f, 0.35f, 1.0f)
			    : (exportStatusPending ? ImVec4(1.0f, 0.72f, 0.25f, 1.0f) : ImVec4(0.2f, 0.8f, 0.2f, 1.0f));
			Util::StatusBanner(ICON_TI_FILE_EXPORT, exportStatus.c_str(), color);
		}
	};

	// ------------------------------------------------------------------ preview controls
	{
		Util::SectionCard card("##StockingPreview", ICON_TI_EYE, T("feature.stocking_material.preview", "Preview"));
		ImGui::TextDisabled("%s", previewActive
		    ? T("feature.stocking_material.mode_preview", "Mode: Preview (live, persistent) — bake + Runtime Shader")
		    : T("feature.stocking_material.mode_runtime", "Mode: Replacement + Runtime — bake/texture preview off"));
		if (previewActive) {
			ImGui::Text("%s: %s", T("feature.stocking_material.preview_material", "Material"), def.name.c_str());
			if (!previewTargetTextures.empty()) {
				ImGui::TextWrapped("%s: %s", T("feature.stocking_material.preview_target", "Target"), previewTargetName.c_str());
			} else {
				ImGui::TextDisabled("%s", T("feature.stocking_material.preview_target_none", "Target: none (definition texture matching)"));
			}
			ImGui::TextDisabled("%s", T("feature.stocking_material.preview_active", "Preview active — live bake + Runtime Shader; leave active for persistent preview."));
			ImGui::Separator();

			const char* emissionLabel = T("feature.stocking_material.emission", "Emission");
			Util::FitNextItemWithLabel(emissionLabel);
			ImGui::SliderFloat(emissionLabel, &def.emission, 0.0f, 2.0f, "%.2f");
			Util::SettingHint(T("feature.stocking_material.emission_hint", "Preview-only effect: shown while previewing; it is not baked into BaseColor/Normal and not part of the final material."), false);
		}

		if (previewActive) {
			if (Util::Button(T("feature.stocking_material.stop_preview", "Stop Preview"))) {
				previewActive = false;
				settings.previewMode = false;
			}
		} else {
			if (Util::Button(T("feature.stocking_material.start_preview", "Start Preview"))) {
				previewActive = true;
				settings.previewMode = true;
			}
		}
		Util::SettingHint(T("feature.stocking_material.preview_hint", "Preview mode keeps the live bake + Runtime Shader active; leave it on for persistent preview (the mode is saved). Stop Preview switches to Replacement + Runtime mode: bake/texture preview off, Runtime Shader active. Use the Export section for markers, parameters, and (when implemented) baked textures."), false);
		bool hijackEnabled = shaderHijackTest.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("feature.stocking_material.hijack_test", "Hijack Test: keep native/PBR material (force our shader)"), &hijackEnabled)) {
			shaderHijackTest.store(hijackEnabled, std::memory_order_relaxed);
		}
		Util::SettingHint(T("feature.stocking_material.hijack_test_hint", "Validation mode: matches current definitions by diffuse texture, keeps the native/PBR material object, and forces the Stocking shader. Final interception will use installed BaseColor-path markers. Uncheck to restore the old material-conversion path."), false);
		if (!previewActive) {
			Util::StatusBanner(ICON_TI_PLAYER_PAUSE, T("feature.stocking_material.preview_stopped", "Replacement + Runtime mode — bake/texture preview off; Runtime Shader stays active."), ImVec4(0.75f, 0.75f, 0.75f, 1.0f));
		}
	}

	// ------------------------------------------------------------------ export
	{
		Util::SectionCard card("##StockingExport", ICON_TI_FILE_EXPORT, T("feature.stocking_material.export_section", "Export"));
		if (Util::Button(T("feature.stocking_material.export_marker_params", "Export Marker + Parameters"))) {
			runExport(false);
		}
		ImGui::SameLine();
		if (Util::Button(T("feature.stocking_material.export_textures", "Export Textures"))) {
			runExport(true);
		}
		Util::SettingHint(T("feature.stocking_material.export_hint", "Export Marker + Parameters writes BaseColor markers and the material parameter asset without baking textures. Export Textures is the separate baked-texture path; it also writes the same markers and parameters and will add baked BaseColor/Normal when the baker is implemented."), false);
		drawExportStatus();
	}

	if (previewActive) {
		// ------------------------------------------------------------------ bake: BaseColor
		{
			Util::SectionCard card("##StockingBakeBaseColor", ICON_TI_PALETTE, T("feature.stocking_material.section_bake_basecolor", "Bake → BaseColor"));
			Util::SettingHint(T("feature.stocking_material.section_bake_basecolor_hint", "Final material: these values are baked into BaseColor. The preview currently shows the live Stocking shader until the baker is implemented."), false);
			Util::SettingColumns columns("##StockingBakeBaseColorColumns");

			ImGui::TextDisabled("%s", T("feature.stocking_material.tint_mode", "Tint Mode"));
			int tintModeIndex = std::clamp(static_cast<int>(def.tintMode), 0, 2);
			const char* tintModeLabels[3] = {
				T("feature.stocking_material.tint_mode_clip", "Clip"),
				T("feature.stocking_material.tint_mode_thickness", "Thickness"),
				T("feature.stocking_material.tint_mode_multiply", "Multiply")
			};
			Util::SegmentedControl("##StockingTintMode", tintModeLabels, 3, tintModeIndex);
			def.tintMode = static_cast<float>(tintModeIndex);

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

			const char* keepShadingLabel = T("feature.stocking_material.tint_keep_shading", "Keep Fabric Shading");
			Util::FitNextItemWithLabel(keepShadingLabel);
			ImGui::SliderFloat(keepShadingLabel, &def.tintKeepShading, 0.0f, 1.0f, "%.2f");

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

	}


	// ------------------------------------------------------------------ runtime shader
	{
		Util::SectionCard card("##StockingRuntime", ICON_TI_SUN, T("feature.stocking_material.section_runtime", "Runtime Shader"));
		Util::SettingHint(T("feature.stocking_material.section_runtime_hint", "These values remain in the CS shader at runtime; they are not baked."), false);
		Util::SettingColumns columns("##StockingRuntimeColumns");

		const char* glossLabel = T("feature.stocking_material.glossiness", "Glossiness");
		Util::FitNextItemWithLabel(glossLabel);
		ImGui::SliderFloat(glossLabel, &def.glossiness, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.glossiness_hint", "Controls the width of the highlight band."));

		const char* specLabel = T("feature.stocking_material.specular_mult", "Specular Multiplier");
		Util::FitNextItemWithLabel(specLabel);
		ImGui::SliderFloat(specLabel, &def.specularMult, 0.0f, 20.0f, "%.2f");

		const char* anisoLabel = T("feature.stocking_material.anisotropy", "Anisotropy");
		Util::FitNextItemWithLabel(anisoLabel);
		ImGui::SliderFloat(anisoLabel, &def.anisotropy, 0.0f, 1.0f, "%.2f");

		columns.Next();

		const char* fineLabel = T("feature.stocking_material.fine_weight", "Fine Lobe Weight");
		Util::FitNextItemWithLabel(fineLabel);
		ImGui::SliderFloat(fineLabel, &def.fineWeight, 0.0f, 1.0f, "%.2f");

		const char* fiberLabel = T("feature.stocking_material.fiber_rotation", "Fibre Rotation");
		Util::FitNextItemWithLabel(fiberLabel);
		ImGui::SliderFloat(fiberLabel, &def.fiberRotation, -180.0f, 180.0f, "%.0f°");

		columns.Next();

		const char* specularTintLabel = T("feature.stocking_material.tint_specular", "Highlight Strength");
		Util::FitNextItemWithLabel(specularTintLabel);
		ImGui::SliderFloat(specularTintLabel, &def.tintSpecularTint, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.tint_specular_hint", "How strongly the specular highlight is recoloured toward Highlight Hue; independent of the main fabric tint."), false);

		const char* highlightHueLabel = T("feature.stocking_material.highlight_hue", "Highlight Hue");
		Util::FitNextItemWithLabel(highlightHueLabel);
		ImGui::SliderFloat(highlightHueLabel, &def.highlightHue, 0.0f, 1.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.highlight_hue_hint", "Highlight colour hue (HSB H), independent of the main tint: 0 = red, 1/3 = green, 2/3 = blue."), false);

		const char* thicknessLabel = T("feature.stocking_material.tint_thickness", "Thickness");
		Util::FitNextItemWithLabel(thicknessLabel);
		ImGui::SliderFloat(thicknessLabel, &def.tintThickness, 0.0f, 2.0f, "%.2f");
		Util::SettingHint(T("feature.stocking_material.tint_thickness_hint", "Thickness mode darkens the grazing parts of the surface."));
	}

	// ------------------------------------------------------------------ save
	{
		Util::SectionCard card("##StockingSave", ICON_TI_DEVICE_FLOPPY, T("feature.stocking_material.save", "Save"));
		if (Util::Button(T("feature.stocking_material.save_button", "Save definition"))) {
			const bool ok = SaveDefinition(def);
			saveStatus = ok ? std::format("saved {}", std::filesystem::path(def.sourceFile).filename().string()) : "save FAILED";
			saveStatusOk = ok;
		}
		if (!saveStatus.empty()) {
			Util::StatusBanner(saveStatusOk ? ICON_TI_CHECK : ICON_TI_ALERT_TRIANGLE, saveStatus.c_str(),
				saveStatusOk ? ImVec4(0.2f, 0.8f, 0.2f, 1.0f) : ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
		}
	}

	// Runtime Shader stays editable in standby. Rebuild every definition's parameter
	// texture when its values change, including the bake-preview gate toggled by Stop/Start.
	for (auto& definition : definitions) {
		const auto values = MakeStockingParams(definition, previewActive);
		if (values != definition.dataSnapshot || !definition.dataTexture) {
			definition.dataTexture = CreateDataTexture(definition);
			definition.dataSnapshot = values;
		}
	}
}
void StockingMaterial::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section) {
		return;
	}
	if (Util::Button(T(TKEY("scan"), "Scan equipped garments"))) {
		ScanEquippedGarments();
	}
	if (!scanStatus.empty()) {
		ImGui::SameLine();
		ImGui::TextDisabled("%s", scanStatus.c_str());
	}
	section.Hint(T(TKEY("scan_hint"), "Read-only list of equipped garment subtrees with one representative BaseColor path."));
	for (const auto& entry : scanEntries) {
		ImGui::BulletText(T(TKEY("scan_mesh"), "%s (%u mesh)"), entry.name.c_str(), entry.meshCount);
		const std::string displayPath = GetScanEntryDisplayPath(entry);
		ImGui::TextDisabled("    %s", displayPath.c_str());
	}
}
