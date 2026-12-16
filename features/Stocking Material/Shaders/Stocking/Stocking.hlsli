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
// definition (8 x 1 RGBA32F, sampled at the texel centres):
//   texel 0: glossiness (0..1), specular mult, anisotropy, fine weight
//   texel 1: normal strength, fibre rotation (deg), knit strength, unused (thread shading removed)
//   texel 2: tint hue (0..1 turns), tint saturation, tint coverage, alpha-driven tint
//   texel 3: tint mode, tint keep shading, tint specular tint, tint thickness
//   texel 4: AO strength, tint colour brightness (HSB value), emission strength, transparency
//   texel 5: knit scale, knit rotation (deg), overall opacity
//   texel 6: highlight hue (0..1 turns), bake-preview enabled (1/0), reserved, reserved
// t104/t107 are unused by other lighting-shader features (t124 is used by LandscapeSeams
// and t125-t127 by ViewAtmosphere, which caused a shader-compile register collision).
Texture2D<float4> TexStockingParams : register(t104);
Texture2D<float4> TexStockingKnit : register(t107);

namespace Stocking
{
	float4 Param(int a_index)
	{
		return TexStockingParams.SampleLevel(SampColorSampler, float2((a_index + 0.5) / 8.0, 0.5), 0);
	}

	float BakePreviewEnabled()
	{
		return Param(6).y;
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

	/** @brief Applies the stocking colour model to material.BaseColor (before the lighting composite). */
	void ApplyBaseColor(inout MaterialProperties a_material, float a_sourceAlpha)
	{
		if (BakePreviewEnabled() <= 0.5) {
			return;
		}
		const float4 params2 = Param(2);
		const float4 params3 = Param(3);
		const float4 params4 = Param(4);

		// KeepShading uses the fabric's own luminance (its transparency cues), captured before any
		// colour slider runs, so hue/saturation/brightness can only change colour, never translucency.
		const float fabricLuma = saturate(dot(a_material.BaseColor, float3(0.2126, 0.7152, 0.0722)) * 2.0);

		// Coverage is the master switch for every added colour: at Coverage=0 the fabric keeps
		// its original colour, and hue/saturation do not touch it either.
		const float coverage = saturate(params2.z);
		// Alpha Driven Tint is a secondary Coverage switch. Its alpha source is the original
		// texture alpha AFTER the Transparency slider; it only scales the colour mix and never
		// modifies the output alpha.
		const float transparency = saturate(params4.w);
		const float drivenAlpha = saturate(a_sourceAlpha) * (1.0 - transparency);
		const float alphaMask = lerp(1.0, drivenAlpha, saturate(params2.w));
		const float effectiveCoverage = coverage * alphaMask;
		float3 tint = a_material.BaseColor;
		if (effectiveCoverage > 0.0) {
			// Saturation around the luminance axis.
			const float luma = dot(a_material.BaseColor, float3(0.2126, 0.7152, 0.0722));
			tint = lerp(luma.xxx, a_material.BaseColor, params2.y);

			// Hue: Rodrigues rotation around the grey axis, preserves luminance.
			const float hueAngle = radians(params2.x * 360.0);
			const float3 greyAxis = float3(0.57735027, 0.57735027, 0.57735027);
			const float hueCos = cos(hueAngle);
			const float hueSin = sin(hueAngle);
			tint = tint * hueCos + cross(greyAxis, tint) * hueSin + greyAxis * dot(greyAxis, tint) * (1.0 - hueCos);

			const float3 hueUnit = saturate(abs(frac(params2.x + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
			// H/S/B describe the exact tint colour only (HSB, all 0..1).
			const float3 target = params4.y * lerp(float3(1.0, 1.0, 1.0), hueUnit, saturate(params2.y));
			if (params3.x > 1.5) {
				tint = lerp(tint, target, effectiveCoverage);
			} else {
				const float structure = lerp(0.35, 1.0, fabricLuma);
				const float gain = lerp(1.0, structure, saturate(params3.y));
				tint = lerp(tint, target * gain, effectiveCoverage);
			}
		}

		a_material.BaseColor = max(tint, 0.0);
	}

	void DirectLight(out DirectLightingOutput a_output, DirectContext a_context, MaterialProperties a_material, float3x3 a_tbnTr, float2 a_uv)
	{
		a_output = (DirectLightingOutput)0;

		const float4 params0 = Param(0);
		const float4 params1 = Param(1);
		const float4 params2 = Param(2);
		const float4 params3 = Param(3);
		const float4 params4 = Param(4);
		const float4 params5 = Param(5);
		const float4 params6 = Param(6);

		const float3 L = normalize(a_context.lightDir);
		const float3 V = normalize(a_context.viewDir);

		// Geometric normal; the normal-mapped normal is mixed in through NormalStrength.
		float3 N = a_context.vertexNormal;
		if (dot(N, N) < 1e-8) {
			N = a_context.worldNormal;
		}
		N = normalize(N);

		// Fibre axis: the tangent. A degenerate or parallel tangent is rebuilt from the normal.
		float3 T = a_tbnTr[0];
		const float tLen2 = dot(T, T);
		if (tLen2 > 1e-8) {
			T *= rsqrt(tLen2);
		}
		if (tLen2 < 1e-8 || abs(dot(T, N)) > 0.99) {
			T = cross(N, abs(N.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0));
		}
		T = normalize(T);

		// Geometric frame for the knit sample, so the weave never inherits the base normal's tilt.
		const float3 side = cross(N, T);
		const float3 fibre = T;

		// Base normal map and the geometric normal are independent perturbations.
		// Stopped preview keeps the original material normal fully and removes the bake-only
		// weave normal; the runtime highlight still runs.
		const bool bakePreview = BakePreviewEnabled() > 0.5;
		const float normalStrength = bakePreview ? saturate(params1.x) : 1.0;
		const float3 mapped = normalize(lerp(N, a_context.worldNormal, normalStrength));
		float3 tilt = mapped - N * dot(mapped, N);

		// Tiling knit normal: additive relief, a first-order swing of the fibre axis, and
		// thread-trough shading.
		const float knit = bakePreview ? saturate(params1.z) : 0.0;
		if (knit > 0.0) {
			const float knitScale = max(params5.x, 0.01);
			const float2 knitUv = a_uv * knitScale;

			float knitRotSin, knitRotCos;
			sincos(radians(params5.y), knitRotSin, knitRotCos);
			const float2 rotated = float2(knitRotCos * knitUv.x - knitRotSin * knitUv.y,
			                              knitRotSin * knitUv.x + knitRotCos * knitUv.y);

			// Gradients from the continuous coordinate, sample uses frac() so tiling works with a clamped sampler.
			const float2 duv = ddx(rotated);
			const float2 dvy = ddy(rotated);
			const float3 raw = TexStockingKnit.SampleGrad(SampColorSampler, frac(rotated), duv, dvy).xyz;
			const float3 knitN = raw * 2.0 - 1.0;

			tilt += (side * knitN.x + fibre * knitN.y) * knit;
		}

		// Sum, renormalise, then rebuild the fibre axis from the combined normal.
		const float3 Nspec = normalize(N + tilt);

		float rotSin, rotCos;
		sincos(radians(params1.y), rotSin, rotCos);
		float3 Tspec = FibreAxis(T, Nspec, rotSin, rotCos);
		const float3 Bspec = normalize(cross(Nspec, Tspec));

		const float glossiness = saturate(params0.x);
		const float roughness = clamp(1.0 - glossiness, 0.02, 1.0);
		const float anisotropy = saturate(params0.z);
		const float fineWeight = saturate(params0.w);
		const float alphaAlong = max(roughness * lerp(1.5, 9.0, anisotropy), 0.05);
		const float alphaFine = max(roughness * 0.30, 0.02);
		const float alphaBroad = max(roughness * 1.60, 0.05);

		const float3 specular = (AnisotropicSpecular(Nspec, Tspec, Bspec, L, V, alphaAlong, alphaFine) * fineWeight +
		                         AnisotropicSpecular(Nspec, Tspec, Bspec, L, V, alphaAlong, alphaBroad) * (1.0 - fineWeight)) *
		                        params0.y * 0.3 * Color::PBRLightingCompensation * a_context.lightColor * a_context.detailedShadow;

		// The composite multiplies diffuse by material.BaseColor (already tinted by ApplyBaseColor).
		const float3 diffuse = saturate(dot(Nspec, L)) * a_context.lightColor * a_context.detailedShadow * Color::BRDFScale;

		a_output.diffuse = diffuse;
		a_output.specular = 0;
		a_output.transmission = specular;

		// Tint follow-through: the highlight follows the hue, and Thickness mode darkens the
		// grazing parts (Beer-Lambert absorption).
		const float3 hueUnit = saturate(abs(frac(params2.x + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
		// Same HSB target colour as ApplyBaseColor (used by Thickness).
		const float3 target = params4.y * lerp(float3(1.0, 1.0, 1.0), hueUnit, saturate(params2.y));

		// Highlight colour is a runtime-only feature: its hue comes purely from
		// Highlight Hue (HSB H at full saturation/value), independent of the main tint's
		// hue/saturation/brightness. Highlight Tint only controls the mix strength.
		const float3 highlightHueUnit = saturate(abs(frac(params6.x + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
		const float3 highlightTarget = max(highlightHueUnit, 0.02);

		// Highlight tint is independent of Coverage and Thickness.
		if (params3.z > 0.0) {
			const float3 specTint = lerp(float3(1.0, 1.0, 1.0), max(highlightTarget, 0.02), saturate(params3.z));
			a_output.transmission *= specTint;
		}

		// Thickness mode follows the stocking colour: denser/grazing parts deepen toward the
		// HSB tint colour (same absorption as v15). It works independently of Coverage and only
		// deepens the diffuse fabric colour; the highlight colour/material is left untouched.
		if (params3.x > 0.5 && params3.x < 1.5 && params3.w > 0.0) {
			const float ndv = saturate(dot(Nspec, V));
			const float path = saturate((1.0 / max(ndv, 0.35) - 1.0) * 0.8) * params3.w;
			const float3 absorb = -log(max(target, 0.02)) + 0.8;
			const float3 depth = exp(-absorb * path * 2.0);
			a_output.diffuse *= depth;
		}
	}

	/** @brief Self-illumination (the emission slider) of the tinted fabric colour. */
	float3 Emission(MaterialProperties a_material)
	{
		if (BakePreviewEnabled() <= 0.5) {
			return float3(0.0, 0.0, 0.0);
		}
		return a_material.BaseColor * max(Param(4).z, 0.0);
	}

	/** @brief Baked weave AO mask, sampled with the same tiling/rotation as the weave normal. */
	float SampleWeaveAo(float2 a_uv)
	{
		const float strength = saturate(Param(1).z);  // Weave Normal Strength gates AO too
		if (strength <= 0.0) {
			return 0.0;
		}
		const float4 params5 = Param(5);
		const float2 knitUv = a_uv * max(params5.x, 0.01);
		float rotSin, rotCos;
		sincos(radians(params5.y), rotSin, rotCos);
		const float2 rotated = float2(rotCos * knitUv.x - rotSin * knitUv.y, rotSin * knitUv.x + rotCos * knitUv.y);
		const float2 duv = ddx(rotated);
		const float2 dvy = ddy(rotated);
		const float ao = TexStockingKnit.SampleGrad(SampColorSampler, frac(rotated), duv, dvy).w;
		return saturate(ao * strength);
	}

	/**
	 * @brief Applies the AO overlay as a black Multiply layer over the final visible image.
	 *
	 * The AO layer has its own alpha t (baked mask × AO Strength). A black Multiply layer at
	 * opacity t equals (1-t) on both the model and the background seen through alpha, so the
	 * single alpha-blended output below reproduces it by folding t into the output alpha.
	 */
	float4 ApplyOcclusionOverlay(float4 a_colorAlpha, float2 a_uv)
	{
		if (BakePreviewEnabled() <= 0.5) {
			return a_colorAlpha;
		}
		const float aoStrength = saturate(Param(4).x);
		const float t = saturate(SampleWeaveAo(a_uv) * aoStrength);
		if (t <= 0.0) {
			return a_colorAlpha;
		}
		const float alpha = saturate(a_colorAlpha.w);
		const float outAlpha = 1.0 - (1.0 - alpha) * (1.0 - t);
		const float3 outColor = outAlpha > 1e-5 ? a_colorAlpha.rgb * (1.0 - t) * alpha / outAlpha : 0.0;
		return float4(outColor, outAlpha);
	}

	/**
	 * @brief Applies the two opacity sliders to the final alpha.
	 *
	 * Transparency multiplies opacity linearly (0 = unchanged, 1 = fully transparent) and only
	 * ever lowers it; the same scaled source alpha is what Alpha Driven Tint reads. Overall
	 * Opacity multiplies the transparency amount (1-alpha): 1 = unchanged, 0 = 3x transparency
	 * (e.g. alpha 0.90 -> 0.70 and 0.70 -> 0.10). Both are independent of Coverage and only touch
	 * alpha, never the RGB colour.
	 */
	float ApplyOpacity(float a_alpha)
	{
		if (BakePreviewEnabled() <= 0.5) {
			return a_alpha;
		}
		const float transparency = saturate(Param(4).w);
		const float overall = saturate(Param(5).z);
		const float alphaBeforeOverall = saturate(a_alpha * (1.0 - transparency));
		const float transparencyScale = 1.0 + 2.0 * (1.0 - overall);
		return saturate(1.0 - (1.0 - alphaBeforeOverall) * transparencyScale);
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
