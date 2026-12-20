#pragma once

// Shared by the edge resolve at display size and the DLSS-G guides at render size.
// No changes to the NVIDIA runtime, the DLSS SR inputs, or the HUD.
namespace FrameWarp
{
	inline constexpr char shader[] = R"hlsl(
cbuffer Warp : register(b0)
{
	row_major float4x4 toRender;
	row_major float4x4 previousToDisplay;
	float4 width, curvature;
	float4 previousWidth, previousCurvature;
	float nearest;
	uint orbit, currentActive, previousActive;
};
Texture2D<float> depthImage : register(t0);
#ifdef GUIDES
Texture2D<float2> motionImage : register(t1);
RWTexture2D<float> displayDepth : register(u0);
RWTexture2D<float2> displayMotion : register(u1);
#else
Texture2D<float4> scene : register(t1);
SamplerState linearClamp : register(s0);
RWTexture2D<float4> warped : register(u0);
#endif

float2 toUV(float4 p)
{
	return 0.5 + float2(0.5, -0.5) * p.xy / max(1e-6, p.w);
}

float2 toNDC(float2 uv)
{
	return (uv - 0.5) * float2(2.0, -2.0);
}

float4 penetration(float2 uv, float4 band)
{
	return max(0.0, band - float4(uv, 1.0 - uv));
}

bool inBand(float2 source, float2 uv, uint2 size)
{
	float2 margin = 0.018 * float(size.x) / size;
	return any(penetration(source, width) > 0) || any(min(uv, 1.0 - uv) <= margin);
}

float2 compressBorder(float2 uv, float4 r)
{
	float4 shift = curvature * r * r / (1.0 + curvature * r);
	return uv + shift.xy - shift.zw;
}

float2 expandBorder(float2 uv)
{
	// Only undo compression inside the image. Extrapolate a motion vector
	// ending outside the previous frame without approaching the rational pole.
	float4 r = penetration(saturate(uv), previousWidth);
	float4 shift = previousCurvature * r * r / max(1e-5, 1.0 - previousCurvature * r);
	return uv - shift.xy + shift.zw;
}

uint2 at(float2 uv, uint2 size)
{
	return min((uint2)(saturate(uv) * size), size - 1);
}

// Solve (a.z + z*b.z) / (a.w + z*b.w) = sampled depth in the rendered view.
float displayZ(float4 a, float4 b, float sceneZ)
{
	float denom = b.z - sceneZ * b.w;
	return abs(denom) > 1e-6 ? saturate((sceneZ * a.w - a.z) / denom) : sceneZ;
}

struct Ray
{
	float2 uv;
	float z;
	bool fixedPixel;
};

Ray lookup(float2 uv, uint2 size, float4 a, float4 b, float2 source)
{
	Ray ray;
	ray.uv = uv;
	ray.z = depthImage[at(uv, size)];
	ray.fixedPixel = ray.z < nearest;
	if (ray.fixedPixel || currentActive == 0) return ray;

	float2 sampleUV = saturate(compressBorder(source, penetration(source, width)));
	float depth = depthImage[at(sampleUV, size)];
	if (orbit != 0) {
		// An orbit moves the eye. Refine the far-ray estimate at the surface.
		float4 surface = a + displayZ(a, b, depth) * b;
		if (surface.w > 1e-5) {
			float2 corrected = toUV(surface);
			sampleUV = saturate(compressBorder(corrected, penetration(corrected, width)));
			depth = depthImage[at(sampleUV, size)];
		}
	}
	if (depth < nearest) {
		// The destination is scenery but its projected source is hidden by
		// the weapon. Extend the nearest visible scenery up to that outline.
		// Keeping the original destination here would show another stationary
		// patch of sky. Only do this in the strip the colour pass replaces.
		ray.fixedPixel = true;
		if (inBand(source, uv, size)) {
			float2 visible = uv;
			float2 hidden = sampleUV;
			[loop] for (int i = 0; i < 7; ++i) {
				float2 probe = (visible + hidden) * 0.5;
				if (depthImage[at(probe, size)] < nearest) hidden = probe;
				else visible = probe;
			}
			ray.uv = visible;
			ray.z = depthImage[at(visible, size)];
		}
		return ray;
	}
	ray.uv = sampleUV;
	ray.z = displayZ(a, b, depth);
	return ray;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint2 size;
#ifdef GUIDES
	displayDepth.GetDimensions(size.x, size.y);
#else
	warped.GetDimensions(size.x, size.y);
#endif
	if (any(id.xy >= size)) return;
	float2 uv = (id.xy + 0.5) / size;
	float4 a = mul(float4(toNDC(uv), 0, 1), toRender);
	float4 b = toRender[2];
	float2 source = toUV(a + (orbit != 0 ? 1.0 : 0.5) * b);
#ifndef GUIDES
	// Keep the runtime's central pixels. Only read the original scene in the
	// outer band and in the runtime's dither footprint at the screen edge.
	if (!inBand(source, uv, size)) return;
#endif
	Ray ray = lookup(uv, size, a, b, source);
#ifdef GUIDES
	float2 motion = motionImage[at(ray.uv, size)];
	float2 velocity = motion;
	if (!ray.fixedPixel && all(isfinite(motion)) && all(abs(motion) < 2.0)) {
		// FO4 stores previous minus current in normalized texture coordinates.
		// Include a return to zero turn on the first stationary frame.
		float2 oldUV = ray.uv + motion;
		if (previousActive != 0) {
			float2 uncompressed = expandBorder(oldUV);
			float4 p = mul(float4(toNDC(uncompressed), depthImage[at(ray.uv, size)], 1), previousToDisplay);
			if (p.w > 1e-5) oldUV = toUV(p);
		}
		velocity = oldUV - uv;
	}
	displayDepth[id.xy] = ray.z;
	displayMotion[id.xy] = velocity;
#else
	if (ray.fixedPixel) {
		warped[id.xy] = scene[at(ray.uv, size)];
		return;
	}
	// At a weapon silhouette use a point sample if any bilinear tap would
	// bring first-person colour into the moving world.
	int2 base = (int2)floor(ray.uv * size - 0.5);
	int2 hi = (int2)size - 1;
	float z0 = depthImage[clamp(base, 0, hi)];
	float z1 = depthImage[clamp(base + int2(0,1), 0, hi)];
	float z2 = depthImage[clamp(base + int2(1,0), 0, hi)];
	float z3 = depthImage[clamp(base + 1, 0, hi)];
	warped[id.xy] = min(min(z0, z1), min(z2, z3)) < nearest ?
		scene[at(ray.uv, size)] : scene.SampleLevel(linearClamp, ray.uv, 0.0);
#endif
}
)hlsl";
}
