#include "BSLightingShaderMaterialStocking.h"

#include "Globals.h"

#include <cstring>
#include <memory>

BSLightingShaderMaterialStocking::~BSLightingShaderMaterialStocking() = default;

BSLightingShaderMaterialStocking* BSLightingShaderMaterialStocking::Make()
{
	auto* scrapHeap = globals::game::memoryManager->GetThreadScrapHeap();
	auto* material = static_cast<BSLightingShaderMaterialStocking*>(scrapHeap->Allocate(sizeof(BSLightingShaderMaterialStocking), 8));
	if (material) {
		std::memset(material, 0, sizeof(BSLightingShaderMaterialStocking));
		std::construct_at(material);
	}
	return material;
}

RE::BSShaderMaterial* BSLightingShaderMaterialStocking::Create()
{
	// Heap, not scrap heap: the canonical material must outlive the load-time temporary.
	return new BSLightingShaderMaterialStocking();
}

void BSLightingShaderMaterialStocking::CopyMembers(RE::BSShaderMaterial* a_other)
{
	BSLightingShaderMaterialBase::CopyMembers(a_other);
}

std::uint32_t BSLightingShaderMaterialStocking::ComputeCRC32(std::uint32_t a_srcHash)
{
	// Keep the stocking material from deduplicating with a vanilla material that has the same fields.
	constexpr std::uint32_t kTag = 0x53544B4D;  // 'STKM'
	a_srcHash = a_srcHash * 33u + kTag;
	return BSLightingShaderMaterialBase::ComputeCRC32(a_srcHash);
}

RE::BSShaderMaterial::Feature BSLightingShaderMaterialStocking::GetFeature() const
{
	// Deliberately kDefault: the engine's feature dispatch must keep seeing a normal lighting material.
	return RE::BSShaderMaterial::Feature::kDefault;
}

bool IsStockingMaterial(const RE::BSShaderMaterial* a_material)
{
	static const void* vtable = [] {
		const BSLightingShaderMaterialStocking probe{};
		return *reinterpret_cast<const void* const*>(&probe);
	}();
	return a_material != nullptr && *reinterpret_cast<const void* const*>(a_material) == vtable;
}
