#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Buffer.h"
#include "Feature.h"
#include "RE/B/BSLightingShaderProperty.h"

namespace RE
{
	class BSGeometry;
	class BSRenderPass;
}

inline constexpr std::uint32_t kStockingPlayerRefFormID = 0x00000014;

/**
 * @brief One fabric material definition, loaded from Data\StockingMaterials\*.json.
 *
 * Equipment definitions are matched by their target actor and that actor's garment subtree
 * (targetRoot) when possible; the diffuse texture path remains a compatibility fallback.
 * A definition carries the appearance parameters that are uploaded as the material's data
 * texture.
 */
struct StockingDefinition
{
	std::string name;
	std::vector<std::string> textures;        // normalized lowercase diffuse texture paths
	std::vector<std::string> normalTextures;  // normalized lowercase normal texture paths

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
	float tintColorValue = 1.0f;   // HSB brightness (value) of the tint colour, 0..1
	float alphaDrivenTint = 0.0f;  // 0..1: scales Coverage by the original texture alpha
	float tintSpecularTint = 0.25f;
	float tintThickness = 1.0f;
	float transparency = 0.0f;    // 0..1 linear opacity multiplier (0 = original, 1 = fully transparent)
	float overallOpacity = 1.0f;  // 0..1: 1 = original, 0 = 3x transparency amount (1-alpha)
	float aoStrength = 0.0f;      // final black multiply AO overlay strength, 0..1

	// knit / weave normal
	float knitScale = 0.2f;
	float knitRotation = 0.0f;
	std::string knitCustomPath;  // relative to the game Data folder
	float knitTargetStd = 0.25f;
	bool knitFlipY = false;

	std::string sourceFile;                                      // JSON file this definition was loaded from
	std::string presetId;                                        // equipment: bound preset id; preset: own stable id
	std::uint32_t targetActorFormID = kStockingPlayerRefFormID;  // equipment target actor reference; player by default
	std::string targetActorName;                                 // optional display name for an NPC target
	std::string targetRoot;                                      // equipment: actor-3D root-child node name; empty for presets/legacy fallback
	bool provisional = false;                                    // transient scan-preview equipment (not persisted)
	eastl::unique_ptr<Texture2D> knitCustom;
	float knitPeriodTexels = 0.0f;
	std::uint32_t knitTextureWidth = 0;

	eastl::unique_ptr<Texture2D> dataTexture;
	std::array<float, 32> dataSnapshot{};
};

/** @brief Runtime parameter snapshot loaded from one equipment's Bake Texture job. */
struct StockingBakedSnapshot
{
	StockingDefinition parameters;
	std::string equipmentSourceFile;
	std::string equipmentName;
	std::string targetRoot;
	std::uint32_t targetActorFormID = kStockingPlayerRefFormID;
	std::vector<std::string> textures;
	std::string jobPath;
	std::string presetId;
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
	void Reset() override;
	void DrawSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void RestoreDefaultSettings() override;
	bool HasDebugSection() const override { return true; }
	void DrawDebugSection() override;

	/** @brief Finds the player-targeted definition matching the material's diffuse texture, or nullptr. */
	const StockingDefinition* FindDefinition(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Finds a live player-targeted Active Equipment definition (never provisional) by diffuse texture. */
	const StockingDefinition* FindActiveDefinitionByMaterial(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Resolves by owning actor + garment subtree first, then by player-scope diffuse fallback. */
	const StockingDefinition* FindDefinitionForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Returns the preset bound to the equipment matching this material. */
	const StockingDefinition* FindPresetForMaterial(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Returns the preset bound to the equipment owning this geometry. */
	const StockingDefinition* FindPresetForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Finds a preset by its stable id. */
	const StockingDefinition* FindPreset(const std::string& a_id) const;
	/** @brief Turns a matching native lighting material into the stocking material type. */
	bool EnsureStockingMaterial(RE::BSLightingShaderProperty* a_property);
	/** @brief Restores converted materials after a definition or global-switch change. */
	void ProcessPendingMaterialRestore();
	/** @brief Resolves the parameter source: baked snapshot when available, otherwise the bound live preset. */
	const StockingDefinition* FindParamSourceForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief Same as FindParamSourceForGeometry for callers without a geometry. */
	const StockingDefinition* FindParamSourceForMaterial(const RE::BSLightingShaderMaterialBase* a_material) const;
	/** @brief True when the current draw should use the baked shader permutation. */
	bool IsBakedShaderForGeometry(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;

	struct GeometryBinding
	{
		const StockingDefinition* definition = nullptr;
		const StockingDefinition* preset = nullptr;
		const StockingDefinition* baked = nullptr;
	};
	/** @brief Read-only: lists the console-selected actor's equipped garment subtrees and diffuse textures. */
	void ScanConsoleSelectedActor();
	/** @brief Reloads definitions from Data\\StockingMaterials and rebuilds their data textures. */
	bool ReloadDefinitions();
	/** @brief Per-draw (render thread) state: whether the current render pass uses the stocking material. */
	static void BeginRenderPass(const RE::BSRenderPass* a_pass);
	static void EndRenderPass();
	static bool IsStockingRenderPassActive();
	static bool IsStockingBakedRenderPassActive();

	std::vector<StockingDefinition> definitions;        // active equipment entries
	std::vector<StockingDefinition> presets;            // pure parameter presets
	std::vector<StockingBakedSnapshot> bakedSnapshots;  // per-equipment snapshots saved by Bake Texture
	std::unordered_map<std::string, std::size_t> byTexture;
	std::string status;
	bool loadedDefinitions = false;

	// knit textures shared by definitions
	eastl::unique_ptr<Texture2D> knitNeutral;  // 1x1 neutral normal fallback when a definition has no custom weave
	std::vector<std::string> customNormals;    // file names in Data\Shaders\Stocking\Custom

	struct Settings
	{
		int selectedDefinition = 0;
		int selectedPreset = 0;
		bool enabled = true;       // global Stocking rendering switch
		bool bakedShader = false;  // use each equipment's Bake Texture snapshot and skip baked operations
	} settings;

	// UI state
	std::string saveStatus;
	bool saveStatusOk = true;
	std::string presetStatus;
	bool presetStatusOk = true;
	std::string bakeStatus;
	bool bakeStatusOk = true;
	bool customNormalsScanned = false;
	bool scanListCollapsed = false;
	int selectedScanIndex = -1;
	std::string previewTargetName;
	std::unordered_set<std::string> previewTargetTextures;
	std::string targetStatus;
	std::uint32_t scanActorFormID = kStockingPlayerRefFormID;
	std::string scanActorName;
	bool scanActorValid = false;
	std::atomic<std::uint32_t> capturedConsoleActorFormID{ 0 };

	struct ScanEntry
	{
		std::string name;
		std::string texture;
		std::uint32_t meshCount = 0;
		std::vector<std::string> textures;
		std::vector<std::string> normalTextures;
	};
	std::vector<ScanEntry> scanEntries;
	std::string scanStatus;

private:
	void LoadDefinitions();
	void LoadPresets();
	struct ConvertedMaterial
	{
		RE::NiPointer<RE::BSLightingShaderProperty> property;
		std::unique_ptr<RE::BSShaderMaterial> original;
	};
	// Material pointers are restored at the frame boundary so render-pass generation never sees
	// a property's material change underneath it. Original clones let a target be removed or
	// the global switch turned off without leaving a dangling stocking material behind.
	std::unordered_map<RE::BSLightingShaderProperty*, ConvertedMaterial> convertedMaterials;
	std::atomic<bool> pendingMaterialRestore{ false };
	void RestoreConvertedMaterials();
	void ClearBakedSnapshots();
	bool LoadBakedSnapshots();
	const StockingBakedSnapshot* FindBakedSnapshotForDefinition(const StockingDefinition& a_definition) const;
	void RebuildDataTextures();
	eastl::unique_ptr<Texture2D> CreateDataTexture(const StockingDefinition& a_definition) const;
	bool LoadCustomKnit(StockingDefinition& a_definition) const;
	bool SaveDefinition(const StockingDefinition& a_definition) const;
	bool WriteBakeJob(StockingDefinition& a_equipment, const StockingDefinition& a_preset, std::string& a_outPath) const;
	bool MaterialMatchesAnyStockingTexture(const RE::BSLightingShaderMaterialBase* a_material) const;
	void SelectScanEntry(int a_index);
	void ClearPreviewTarget();
	int CreateProvisionalTarget(const ScanEntry& a_entry, const std::unordered_set<std::string>& a_textures);
	bool CommitProvisionalTarget(std::string& a_outPath);
	void RemoveProvisionalTarget();
	void RebuildTextureIndex();
	void InvalidateBindingRenderPasses();
	void InvalidateGeometryLookupCache();
	GeometryBinding ResolveGeometryBinding(const RE::BSGeometry* a_geometry, const RE::BSLightingShaderMaterialBase* a_material) const;
	int CreateTargetDefinition(const ScanEntry& a_entry, const std::unordered_set<std::string>& a_textures);
	std::string GetScanEntryDisplayPath(const ScanEntry& a_entry) const;
	void RefreshCustomNormals();
	mutable std::atomic<std::uint64_t> geometryLookupEpoch{ 1 };
};
