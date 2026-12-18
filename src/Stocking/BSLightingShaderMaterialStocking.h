#pragma once

#include "Feature.h"

/**
 * @brief A fabric (stocking) lighting material, parallel to the native lighting materials.
 *
 * The engine treats it like a default lighting material (GetFeature() == kDefault); a
 * LightingShaderFlags bit selects the stocking shader permutation instead of branching in
 * every lighting shader. Appearance parameters live in a per-material data texture owned by
 * the material definition, so no native material field is rewritten.
 */
class BSLightingShaderMaterialStocking : public RE::BSLightingShaderMaterialBase
{
public:
	~BSLightingShaderMaterialStocking() override;

	// RE::BSShaderMaterial
	RE::BSShaderMaterial* Create() override;                       // 01
	void CopyMembers(RE::BSShaderMaterial* a_other) override;      // 02
	std::uint32_t ComputeCRC32(std::uint32_t a_srcHash) override;  // 04
	Feature GetFeature() const override;                           // 06

	/** @brief Scrap-heap temporary used while a shader property is being prepared. */
	static BSLightingShaderMaterialStocking* Make();
};

/** @brief True when the material's dynamic type is exactly BSLightingShaderMaterialStocking. */
bool IsStockingMaterial(const RE::BSShaderMaterial* a_material);
