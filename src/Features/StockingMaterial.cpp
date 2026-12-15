#include "StockingMaterial.h"

#include "Globals.h"
#include "Hooks.h"
#include "IconsTabler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Stocking/BSLightingShaderMaterialStocking.h"
#include "Utils/UI.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <format>
#include <stdexcept>

#define I18N_KEY_PREFIX "feature.stocking_material."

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

			feature.EnsureStockingMaterial(a_property);
			if (!IsStockingMaterial(a_property->material)) {
				return renderPasses;
			}

			for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
				if (!pass->shader || pass->shader->shaderType != RE::BSShader::Type::Lighting) {
					continue;
				}

				const auto technique = pass->passEnum - SIE::ShaderCache::LightingTechniqueStart;
				auto flags = technique & ~(~0u << 24);
				const auto type = SIE::ShaderCache::GetLightingPassTechnique(pass->passEnum);

				flags &= ~(static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr) |
				           static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Deferred) |
				           static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Specular));
				flags |= static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::StockingMaterial);

				pass->passEnum = ((static_cast<std::uint32_t>(type) << 24) | flags) + SIE::ShaderCache::LightingTechniqueStart;
			}

			return renderPasses;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSStockingShader_SetupGeometry
	{
		static void thunk(RE::BSLightingShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_renderFlags)
		{
			auto& feature = globals::features::stockingMaterial;
			if (feature.loaded && feature.loadedDefinitions && a_pass && a_pass->shaderProperty) {
				if (auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(a_pass->shaderProperty);
					property && IsStockingMaterial(property->material)) {
					if (const auto* def = feature.FindDefinition(static_cast<RE::BSLightingShaderMaterialBase*>(property->material)); def && def->dataTexture) {
						ID3D11ShaderResourceView* srv = def->dataTexture->srv.get();
						globals::d3d::context->PSSetShaderResources(124, 1, &srv);
					}
				}
			}
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void StockingMaterial::SetupResources()
{
	LoadDefinitions();
	RebuildDataTextures();
}

void StockingMaterial::PostPostLoad()
{
	stl::write_vfunc<0x2A, BSStockingProperty_GetRenderPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x6, BSStockingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	logger::info("[StockingMaterial] hooks installed");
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
			def.tintHue = config.value("tintHue", def.tintHue);
			def.tintSaturation = config.value("tintSaturation", def.tintSaturation);
			def.tintOverride = config.value("tintOverride", def.tintOverride);
			def.tintValue = config.value("tintValue", def.tintValue);
			def.tintMode = config.value("tintMode", def.tintMode);
			def.tintKeepShading = config.value("tintKeepShading", def.tintKeepShading);
			def.tintSpecularTint = config.value("tintSpecularTint", def.tintSpecularTint);
			def.tintThickness = config.value("tintThickness", def.tintThickness);
			def.baseColorMult = config.value("baseColorMult", def.baseColorMult);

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

	const float values[8][4] = {
		{ a_definition.glossiness, a_definition.specularMult, a_definition.anisotropy, a_definition.fineWeight },
		{ a_definition.normalStrength, a_definition.fiberRotation, a_definition.knitStrength, a_definition.knitShading },
		{ a_definition.tintHue, a_definition.tintSaturation, a_definition.tintOverride, a_definition.tintValue },
		{ a_definition.tintMode, a_definition.tintKeepShading, a_definition.tintSpecularTint, a_definition.tintThickness },
		{ a_definition.baseColorMult, 0.0f, 0.0f, 0.0f },
		{ 0.0f, 0.0f, 0.0f, 0.0f },
		{ 0.0f, 0.0f, 0.0f, 0.0f },
		{ 0.0f, 0.0f, 0.0f, 0.0f }
	};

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
	data.pSysMem = values;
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
	}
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
	const auto it = byTexture.find(NormalizeTexturePath(name));
	return it != byTexture.end() ? &definitions[it->second] : nullptr;
}

bool StockingMaterial::EnsureStockingMaterial(RE::BSLightingShaderProperty* a_property)
{
	if (!a_property || !a_property->material) {
		return false;
	}
	if (a_property->material->GetType() != RE::BSShaderMaterial::Type::kLighting) {
		return false;
	}
	if (IsStockingMaterial(a_property->material)) {
		return true;
	}

	auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(a_property->material);
	if (base->GetFeature() != RE::BSShaderMaterial::Feature::kDefault) {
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
		logger::info("[StockingMaterial] converted '{}' -> '{}'", def->name, textureName);
	}
	return converted;
}

void StockingMaterial::DrawSettings()
{
	Util::SectionCard card("##StockingMaterialDefinitions", ICON_TI_PALETTE, T("feature.stocking_material.definitions", "Material Definitions"));

	ImGui::TextWrapped("%s", status.c_str());
	if (ImGui::Button(T("feature.stocking_material.reload", "Reload definitions"))) {
		SetupResources();
	}

	if (definitions.empty()) {
		ImGui::TextDisabled("%s", T("feature.stocking_material.empty", "No definitions loaded."));
		return;
	}

	for (const auto& def : definitions) {
		ImGui::BulletText("%s", def.name.c_str());
	}
}
