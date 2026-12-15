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
//   texel 1: normal strength, fibre rotation (deg), knit strength, knit shading
//   texel 2: tint hue (0..1 turns), tint saturation, tint coverage, alpha-driven tint
//   texel 3: tint mode, tint keep shading, tint specular tint, tint thickness
//   texel 4: unused, tint colour brightness (HSB value), emission strength, opacity contrast
//   texel 5: knit scale, knit rotation (deg), overall opacity
Texture2D<float4> TexStockingParams : register(t124);
Texture2D<float4> TexStockingKnit : register(t125);

namespace Stocking
{
	float4 Param(int a_index)
	{
		return TexStockingParams.SampleLevel(SampColorSampler, float2((a_index + 0.5) / 8.0, 0.5), 0);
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
		const float4 params2 = Param(2);
		const float4 params3 = Param(3);
		const float4 params4 = Param(4);

		// KeepShading uses the fabric's own luminance (its transparency cues), captured before any
		// colour slider runs, so hue/saturation/brightness can only change colour, never translucency.
		const float fabricLuma = saturate(dot(a_material.BaseColor, float3(0.2126, 0.7152, 0.0722)) * 2.0);

		// Coverage is the master switch for every added colour: at Coverage=0 the fabric keeps
		// its original colour, and hue/saturation do not touch it either.
		const float coverage = saturate(params2.z);
		// Alpha Driven Tint is a secondary Coverage switch: low original alpha => less recolouring.
		// It only scales the colour mix and never modifies the output alpha.
		const float alphaMask = lerp(1.0, saturate(a_sourceAlpha), saturate(params2.w));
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
		const float normalStrength = saturate(params1.x);
		const float3 mapped = normalize(lerp(N, a_context.worldNormal, normalStrength));
		float3 tilt = mapped - N * dot(mapped, N);

		// Tiling knit normal: additive relief, a first-order swing of the fibre axis, and
		// thread-trough shading.
		const float knit = saturate(params1.z);
		float knitAzimuth = 0.0;
		float knitShade = 1.0;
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
			knitAzimuth = knitN.x * knit * 0.15;
			const float thread = saturate(0.5 + knitN.y * 2.0);
			knitShade = lerp(1.0, thread, saturate(params1.w));
		}

		// Sum, renormalise, then rebuild the fibre axis from the combined normal.
		const float3 Nspec = normalize(N + tilt);

		float rotSin, rotCos;
		sincos(radians(params1.y), rotSin, rotCos);
		float3 Tspec = FibreAxis(T, Nspec, rotSin, rotCos);
		if (knitAzimuth != 0.0) {
			float asin, acos;
			sincos(knitAzimuth, asin, acos);
			const float3 binormal = cross(Nspec, Tspec);
			Tspec = normalize(Tspec * acos + binormal * asin);
		}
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

		// Knit micro occlusion on the base and the highlight.
		a_output.diffuse *= knitShade;
		a_output.specular *= knitShade;
		a_output.transmission *= knitShade;

		// Tint follow-through: the highlight follows the hue, and Thickness mode darkens the
		// grazing parts (Beer-Lambert absorption).
		const float3 hueUnit = saturate(abs(frac(params2.x + float3(1.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
		// Same HSB target colour as ApplyBaseColor.
		const float3 target = params4.y * lerp(float3(1.0, 1.0, 1.0), hueUnit, saturate(params2.y));

		// Highlight tint is independent of Coverage and Thickness: the highlight colour is
		// only controlled by Tint Highlight (and the HSB colour it points at).
		if (params3.z > 0.0) {
			const float3 specTint = lerp(float3(1.0, 1.0, 1.0), max(target, 0.02), saturate(params3.z));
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
		return a_material.BaseColor * max(Param(4).z, 0.0);
	}

	/**
	 * @brief Applies the two opacity sliders to the final texture alpha.
	 *
	 * Opacity Contrast stretches the original texture alpha around 0.5 (fully transparent stays 0,
	 * fully opaque stays 1), so mid alpha values become more/less transparent; it has no effect on
	 * a fully opaque texture. Overall Opacity then scales the result (1 = unchanged, 0 = invisible).
	 * Both are independent of Coverage and only touch the output alpha, never the RGB colour.
	 */
	float ApplyOpacity(float a_alpha, float a_sourceAlpha)
	{
		const float contrast = clamp(Param(4).w, 0.0, 2.0);
		const float overall = saturate(Param(5).z);
		// The contrast curve reads the same original texture alpha as Alpha Driven Tint; the
		// resulting ratio is applied to the final alpha so material/vertex alpha still survive.
		const float source = saturate(a_sourceAlpha);
		const float contrasted = lerp(source, smoothstep(0.0, 1.0, source), contrast);
		const float contrastGain = source > 1e-4 ? contrasted / source : 1.0;
		return saturate(a_alpha * contrastGain * overall);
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
