#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Buffer.h"
#include "Feature.h"

namespace RE
{
	class BSGeometry;
	class BSRenderPass;
}

/**
 * @brief One fabric material definition, loaded from Data\StockingMaterials\*.json.
 *
 * Equipment definitions are matched by their player-3D garment subtree (targetRoot) when
 * possible; the diffuse texture path remains a compatibility fallback. A definition carries
 * the appearance parameters that are uploaded as the material's data texture.
 */
struct StockingDefinition
{
	std::string name;
	std::vector<std::string> textures;  // normalized lowercase diffuse texture paths

	float glossiness = 0.85f;
	float specularMult = 1.0f;
	float anisotropy = 0.85f;
	float fineWeight = 0.25f;
	float normalStrength = 1.0f;
	float fiberRotation = 0.0f;
	float knitStrength = 0.0f;
	float knitShading = 0.0f;

	float tintHue = 0.0f;         // HSB hue 0..1 (0 red, 1/3 green, 2/3 blue)
	float highlightHue = 0.0f;    // separate HSB hue for Highlight Tint (0..1 turns)
	float tintSaturation = 1.0f;  // HSB saturation 0..1
	float tintOverride = 0.0f;
	float tintColorValue = 1.0f;  // HSB brightness (value) of the tint colour, 0..1
	float alphaDrivenTint = 0.0f;  // 0..1: scales Coverage by the original texture alpha
	float tintMode = 0.0f;
	float tintKeepShading = 1.0f;
	float tintSpecularTint = 0.25f;
	float tintThickness = 1.0f;
	float transparency = 0.0f;     // 0..1 linear opacity multiplier (0 = original, 1 = fully transparent)
	float overallOpacity = 1.0f;   // 0..1: 1 = original, 0 = 3x transparency amount (1-alpha)
	float aoStrength = 0.0f;       // final black multiply AO overlay strength, 0..1

	// knit / weave normal
	float knitScale = 0.2f;
	float knitRotation = 0.0f;
	std::string knitCustomPath;  // relative to the game Data folder
	float knitTargetStd = 0.25f;
	bool knitFlipY = false;

	std::string sourceFile;  // JSON file this definition was loaded from
	std::string presetId;    // equipment: bound preset id; preset: own stable id
	std::string targetRoot;  // equipment: player-3D root-child node name; empty for presets/legacy fallback
	bool provisional = false;  // transient scan-preview equipment (not persisted)
	eastl::unique_ptr<Texture2D> knitCustom;
	float knitPeriodTexels = 0.0f;
	std::uint32_t knitTextureWidth = 0;

	eastl::unique_ptr<Texture2D> dataTexture;
	std::array<float, 32> dataSnapshot{};
};

/**
 * @brief Proof-of-concept host for the stocking material type.
 *
 * It loads material definitions and turns matching native lighting materials into
 * BSLightingShaderMaterialStocking, which selects its own lighting shader permutation.
 */
struct StockingMaterial final : Feature
{
public:
	std::string GetName() override { return "Stocking Material"; }
	std::string GetDisplayName() override { return T("feature.stocking_material.name", "Stocking Material"); }
	std::string GetShortName() override { return "StockingMaterial"; }
	std::string_view GetCategory() const override { return FeatureCategories::kMaterials; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.stocking_material.description", "A fabric material type parallel to the native lighting materials, with anisotropic highlights driven by per-material definitions."),
			{ T("feature.stocking_material.key_feature_1", "Material definitions in Data\\StockingMaterials"),
				T("feature.stocking_material.key_feature_2", "Anisotropic fabric highlight"),
				T("feature.stocking_material.key_feature_3", "No mesh selection or per-draw masking") } };
	}

	void SetupResources() override;
	void PostPostLoad() override;
	void DrawSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void RestoreDefaultSettings() override;
	bool HasDebugSection() const override { return true; }
	void DrawDebugSection() override;

	/** @brief Finds the definition matching the material's diffuse texture, or nullptr. */
	const StockingDefinition* FindDefinition(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Finds a live Active Equipment definition (never a provisional scan target) by diffuse texture. */
	const StockingDefinition* FindActiveDefinitionByMaterial(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Resolves the definition by the geometry's player-3D garment subtree first, then by diffuse texture. */
	const StockingDefinition* FindDefinitionForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Returns the preset bound to the equipment matching this material. */
	const StockingDefinition* FindPresetForMaterial(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Returns the preset bound to the equipment owning this geometry. */
	const StockingDefinition* FindPresetForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Finds a preset by its stable id. */
	const StockingDefinition* FindPreset(const std::string& a_id) const;
	const StockingDefinition* FindExportedPreset(const std::string& a_id) const;
	bool SaveExportDocument(const std::string& a_documentId, bool a_exportTextures, std::string& a_outPath, std::size_t& a_outMarkerCount) const;
	void RefreshExportDocuments(bool a_reloadApplied = true);
	bool LoadExportDocument(const std::string& a_documentId);
	/** @brief Test mode: true when this native/PBR material should keep its class but use the Stocking shader. */
	bool IsShaderHijackMaterial(const RE::BSLightingShaderMaterialBase* a_material, const RE::BSGeometry* a_geometry = nullptr) const;
	/** @brief Turns a matching native lighting material into the stocking material type. */
	bool EnsureStockingMaterial(RE::BSLightingShaderProperty* a_property);
	/** @brief Read-only: lists the currently equipped garment subtrees and their diffuse textures. */
	void ScanEquippedGarments();
	/** @brief Reloads definitions from Data\\StockingMaterials and rebuilds their data textures. */
	bool ReloadDefinitions();
	/** @brief Per-draw (render thread) state: whether the current render pass uses the stocking material. */
	static void BeginRenderPass(const RE::BSRenderPass* a_pass);
	static void EndRenderPass();
	static bool IsStockingRenderPassActive();

	std::vector<StockingDefinition> definitions;  // active equipment entries
	std::vector<StockingDefinition> presets;      // pure parameter presets
	std::vector<StockingDefinition> exportedEquipment;  // runtime bindings loaded from the applied export document
	std::vector<StockingDefinition> exportedPresets;
	std::unordered_map<std::string, std::size_t> exportedByTexture;
	bool exportedBindingsLoaded = false;
	struct ExportDocumentInfo
	{
		std::string id;
		std::string name;
	};
	std::vector<ExportDocumentInfo> exportDocuments;
	int selectedExportDocument = -1;
	std::unordered_map<std::string, std::size_t> byTexture;
	std::string status;
	bool loadedDefinitions = false;

	// knit textures shared by definitions
	eastl::unique_ptr<Texture2D> knitNeutral;  // 1x1 neutral normal fallback when a definition has no custom weave
	std::vector<std::string> customNormals;  // file names in Data\Shaders\Stocking\Custom

	struct Settings
	{
		int selectedDefinition = 0;
		int selectedPreset = 0;
		bool previewMode = true;  // true = live Preview (persistent), false = Replacement + Runtime
		std::string appliedExportDocument;  // export document id currently applied to runtime
	} settings;

	// UI state
	std::string saveStatus;
	bool saveStatusOk = true;
	bool previewActive = true;
	std::atomic<bool> shaderHijackTest{ true };  // validation mode: keep native/PBR material, force our shader
	std::unordered_set<const void*> hijackLogged;  // diagnostic dedup for hijack-test matches
	std::string exportStatus;
	bool exportStatusOk = true;
	std::string presetStatus;
	bool presetStatusOk = true;
	bool exportStatusPending = false;
	bool customNormalsScanned = false;
	bool scanListCollapsed = false;
	int selectedScanIndex = -1;
	std::string previewTargetName;
	std::unordered_set<std::string> previewTargetTextures;
	std::string targetStatus;

	struct ScanEntry
	{
		std::string name;
		std::string texture;
		std::uint32_t meshCount = 0;
		std::vector<std::string> textures;
	};
	std::vector<ScanEntry> scanEntries;
	std::string scanStatus;

private:
	void LoadDefinitions();
	void LoadPresets();
	void RebuildDataTextures();
	eastl::unique_ptr<Texture2D> CreateDataTexture(const StockingDefinition& a_definition) const;
	bool LoadCustomKnit(StockingDefinition& a_definition) const;
	bool SaveDefinition(const StockingDefinition& a_definition) const;
	bool ExportBaseColorMarkers(const std::string& a_label, const std::vector<std::string>& a_textures, std::string& a_outDirectory, std::size_t& a_outCount) const;
	bool ExportMaterialAsset(const StockingDefinition& a_definition, const std::string& a_label, const std::vector<std::string>& a_textures, bool a_texturesExported, std::string& a_outPath) const;
	void SelectScanEntry(int a_index);
	void ClearPreviewTarget();
	int CreateProvisionalTarget(const ScanEntry& a_entry, const std::unordered_set<std::string>& a_textures);
	bool CommitProvisionalTarget(std::string& a_outPath);
	void RemoveProvisionalTarget();
	void RebuildTextureIndex();
	void InvalidatePlayerRenderPasses();
	int CreateTargetDefinition(const ScanEntry& a_entry, const std::unordered_set<std::string>& a_textures);
	std::string GetScanEntryDisplayPath(const ScanEntry& a_entry) const;
	void RefreshCustomNormals();
	void ClearExportedRuntimeState();
	std::string NextExportDocumentId() const;
};
