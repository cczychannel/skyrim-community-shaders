#ifndef STOCKING_HLSLI
#define STOCKING_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/LightingCommon.hlsli"
#include "Common/Math.hlsli"

// [demo] Stocking material shading. Only compiled for the CS_STOCKING_MATERIAL permutation.
//
// Per-material parameters are uploaded through a small data texture owned by the material
// definition:
//   texel 0: glossiness, specular mult, anisotropy, fine weight
//   texel 1: normal strength, fibre rotation (deg), knit strength, knit shading
//   texel 2: tint hue (deg), tint saturation, tint coverage, tint value
//   texel 3: tint mode, tint keep shading, tint specular tint, tint thickness
Texture2D<float4> TexStockingParams : register(t124);

namespace Stocking
{
	float4 Param(int a_index)
	{
		return TexStockingParams.SampleLevel(SampColorSampler, float2((a_index + 0.5) / 4.0, 0.5), 0);
	}

	float3 FibreAxis(float3 a_fibre, float3 a_normal, float a_rotSin, float a_rotCos)
	{
		float3 T = a_fibre - a_normal * dot(a_normal, a_fibre);
		const float len = length(T);
		if (len > 1e-5) {
			T /= len;
		} else {
			T = normalize(cross(a_normal, abs(a_normal.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0)));
		}
		const float3 B = cross(T, a_normal);
		return normalize(a_rotCos * T + a_rotSin * B);
	}

	float3 AnisotropicSpecular(float3 a_normal, float3 a_tangent, float3 a_bitangent, float3 a_lightDir, float3 a_viewDir, float a_alphaAlong, float a_alphaAcross)
	{
		const float3 H = normalize(a_lightDir + a_viewDir);
		const float NdotL = saturate(dot(a_normal, a_lightDir));
		const float NdotV = saturate(abs(dot(a_normal, a_viewDir))) + 1e-4;
		const float NdotH = saturate(dot(a_normal, H));
		const float D = BRDF::D_AnisoGGX(a_alphaAlong, a_alphaAcross, NdotH, dot(a_tangent, H), dot(a_bitangent, H));
		const float Vis = BRDF::Vis_SmithJointAniso(a_alphaAlong, a_alphaAcross, NdotL, NdotV, dot(a_tangent, a_lightDir), dot(a_bitangent, a_lightDir), dot(a_tangent, a_viewDir), dot(a_bitangent, a_viewDir));
		const float3 F = BRDF::F_Schlick(float3(0.045, 0.045, 0.045), saturate(dot(a_viewDir, H)));
		return D * Vis * F * NdotL;
	}

	void DirectLight(out DirectLightingOutput a_output, DirectContext a_context, MaterialProperties a_material, float3x3 a_tbnTr, float2 a_uv)
	{
		a_output = (DirectLightingOutput)0;

		const float4 params0 = Param(0);
		const float4 params1 = Param(1);
		const float4 params2 = Param(2);
		const float4 params3 = Param(3);

		const float3 L = normalize(a_context.lightDir);
		const float3 V = normalize(a_context.viewDir);
		const float3 N = normalize(a_context.worldNormal);

		const float rotation = radians(params1.y);
		float3 T = FibreAxis(a_tbnTr[0], N, sin(rotation), cos(rotation));
		const float3 B = normalize(cross(N, T));

		const float glossiness = saturate(params0.x);
		const float roughness = clamp(1.0 - glossiness, 0.02, 1.0);
		const float anisotropy = saturate(params0.z);
		const float fineWeight = saturate(params0.w);
		const float alphaAlong = max(roughness * lerp(1.5, 9.0, anisotropy), 0.05);
		const float alphaFine = max(roughness * 0.30, 0.02);
		const float alphaBroad = max(roughness * 1.60, 0.05);

		float3 specular = AnisotropicSpecular(N, T, B, L, V, alphaAlong, alphaFine) * fineWeight +
		                  AnisotropicSpecular(N, T, B, L, V, alphaAlong, alphaBroad) * (1.0 - fineWeight);
		specular *= params0.y * a_context.lightColor * a_context.detailedShadow * Color::BRDFScale;

		float3 baseColor = a_material.BaseColor;
		const float tintCoverage = saturate(params2.z);
		if (tintCoverage > 0.0) {
			const float3 hueUnit = saturate(abs(frac(params2.x / 360.0 + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
			const float3 target = params2.w * lerp(float3(1.0, 1.0, 1.0), hueUnit, saturate(params2.y));
			const float luma = dot(baseColor, float3(0.2126, 0.7152, 0.0722));
			const float structure = lerp(0.35, 1.0, saturate(luma * 2.0));
			const float gain = lerp(1.0, structure, saturate(params3.y));
			baseColor = lerp(baseColor, target * gain, tintCoverage);
		}

		a_output.diffuse = LightDisk::DiffuseCosine(dot(N, L), a_context.lightDisk) * baseColor * a_context.lightColor * a_context.detailedShadow * Color::BRDFScale;
		a_output.specular = specular;
	}

	void GetIndirectLobeWeights(out IndirectLobeWeights a_lobeWeights, IndirectContext a_context, MaterialProperties a_material)
	{
		a_lobeWeights = (IndirectLobeWeights)0;
		a_lobeWeights.diffuse = a_material.BaseColor;

		const float NdotV = saturate(dot(normalize(a_context.worldNormal), normalize(a_context.viewDir)));
		const float2 envBRDF = BRDF::EnvBRDF(0.5, NdotV);
		a_lobeWeights.specular = saturate(float3(0.045, 0.045, 0.045) * envBRDF.x + envBRDF.y);
	}
}

#endif  // STOCKING_HLSLI
