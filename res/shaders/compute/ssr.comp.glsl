#version 450

// Custom compute SSR: connect Camera.camera to this pass's camera input.
// Feed sceneColor from linear HDR lighting, before compose/tone mapping; the
// remaining images come from Geometry. Misses and background preserve sceneColor.
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D sceneColor;
layout(set = 0, binding = 1) uniform sampler2D worldPosition;
layout(set = 0, binding = 2) uniform sampler2D viewNormal;
layout(set = 0, binding = 3) uniform sampler2D metallicRoughness;
layout(set = 0, binding = 4) uniform sampler2D albedo;
layout(set = 0, binding = 5, rgba16f) uniform writeonly image2D outputImage;
layout(std140, set = 0, binding = 7) uniform CameraUBO
{
	mat4 viewProj;
	mat4 view;
} camera;

// Bounded quality settings, in world/view units. Quadratic spacing spends more
// of the 96 steps near the receiver. Six refinements resolve a crossing bracket;
// thickness rejects depth discontinuities rather than treating them as surfaces.
const int kMarchSteps = 96;
const int kRefineSteps = 6;
const float kMaxDistance = 12.0;
const float kOriginBias = 0.03;
const float kMinHitDistance = 0.10;
const float kThickness = 0.12;
const float kEdgeFade = 0.08;

bool finiteVector(vec3 value)
{
	return !any(isnan(value)) && !any(isinf(value));
}

bool projectWorld(vec3 position, out vec2 uv)
{
	vec4 clip = camera.viewProj * vec4(position, 1.0);
	if (clip.w <= 0.00001 || any(isnan(clip)) || any(isinf(clip)))
		return false;
	vec3 ndc = clip.xyz / clip.w;
	// The camera projection already flips Y. Do not flip UV a second time.
	uv = ndc.xy * 0.5 + 0.5;
	return ndc.z >= 0.0 && ndc.z <= 1.0
		&& all(greaterThanEqual(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)));
}

bool depthDifference(vec3 position, vec2 uv, out float difference, out float surfaceDepth)
{
	// Nearest G-buffer reads avoid inventing positions between two surfaces at
	// silhouettes. gPosition.w is one for geometry and zero for the background.
	ivec2 pixel = ivec2(uv * vec2(textureSize(worldPosition, 0)));
	vec4 surface = texelFetch(worldPosition, pixel, 0);
	if (surface.w < 0.5 || !finiteVector(surface.xyz))
		return false;
	// Camera view space is right-handed: visible surfaces have negative Z.
	surfaceDepth = -(camera.view * vec4(surface.xyz, 1.0)).z;
	float rayDepth = -(camera.view * vec4(position, 1.0)).z;
	difference = rayDepth - surfaceDepth;
	return surfaceDepth > 0.0 && rayDepth > 0.0;
}

void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 extent = imageSize(outputImage);
	if (any(greaterThanEqual(pixel, extent)))
		return;

	vec4 base = texelFetch(sceneColor, pixel, 0);
	imageStore(outputImage, pixel, base);
	vec4 surface = texelFetch(worldPosition, pixel, 0);
	vec3 normalVS = texelFetch(viewNormal, pixel, 0).xyz;
	if (surface.w < 0.5 || !finiteVector(surface.xyz) || !finiteVector(normalVS)
		|| dot(normalVS, normalVS) < 0.0001)
		return;
	normalVS = normalize(normalVS);
	vec3 positionVS = (camera.view * vec4(surface.xyz, 1.0)).xyz;
	if (!finiteVector(positionVS) || positionVS.z >= -0.0001)
		return;
	vec3 incidentVS = normalize(positionVS);
	float nDotV = clamp(dot(normalVS, -incidentVS), 0.0, 1.0);
	if (nDotV <= 0.001)
		return;

	vec2 material = clamp(texelFetch(metallicRoughness, pixel, 0).rg, 0.0, 1.0);
	float roughnessConfidence = 1.0 - smoothstep(0.15, 0.85, material.y);
	if (roughnessConfidence <= 0.0)
		return;
	vec3 rayVS = normalize(reflect(incidentVS, normalVS));
	mat3 viewToWorld = transpose(mat3(camera.view));
	vec3 rayWS = normalize(viewToWorld * rayVS);
	vec3 origin = surface.xyz + normalize(viewToWorld * normalVS) * kOriginBias;
	float previousDistance = 0.0;
	float previousDifference = 0.0;
	bool previousValid = false;

	for (int step = 1; step <= kMarchSteps; ++step)
	{
		float fraction = float(step) / float(kMarchSteps);
		float distance = kMaxDistance * fraction * fraction;
		vec3 samplePosition = origin + rayWS * distance;
		vec2 uv;
		if (!projectWorld(samplePosition, uv))
			break;
		float difference, surfaceDepth;
		bool valid = depthDifference(samplePosition, uv, difference, surfaceDepth);
		if (valid && previousValid && previousDifference < 0.0 && difference >= 0.0)
		{
			float low = previousDistance;
			float high = distance;
			bool refined = true;
			for (int iteration = 0; iteration < kRefineSteps; ++iteration)
			{
				float middle = (low + high) * 0.5;
				vec3 midpoint = origin + rayWS * middle;
				vec2 middleUV;
				float middleDifference, middleDepth;
				if (!projectWorld(midpoint, middleUV)
					|| !depthDifference(midpoint, middleUV, middleDifference, middleDepth))
				{
					refined = false;
					break;
				}
				if (middleDifference < 0.0)
					low = middle;
				else
					high = middle;
			}

			vec3 hitPosition = origin + rayWS * high;
			vec2 hitUV;
			float hitDifference, hitDepth;
			if (refined && projectWorld(hitPosition, hitUV)
				&& depthDifference(hitPosition, hitUV, hitDifference, hitDepth))
			{
				ivec2 hitPixel = ivec2(hitUV * vec2(extent));
				vec3 hitSurface = texelFetch(worldPosition, hitPixel, 0).xyz;
				vec3 hitNormal = texelFetch(viewNormal, hitPixel, 0).xyz;
				float thickness = kThickness + min(hitDepth * 0.002, 0.08);
				bool frontFacing = finiteVector(hitNormal) && dot(hitNormal, rayVS) < -0.01;
				if (hitDifference >= 0.0 && hitDifference < thickness && frontFacing
					&& length(hitSurface - surface.xyz) > kMinHitDistance)
				{
					float edge = min(min(hitUV.x, hitUV.y), min(1.0 - hitUV.x, 1.0 - hitUV.y));
					float confidence = smoothstep(0.0, kEdgeFade, edge) * (1.0 - high / kMaxDistance)
						* roughnessConfidence * (1.0 - smoothstep(0.0, thickness, hitDifference));
					vec3 baseColor = clamp(texelFetch(albedo, pixel, 0).rgb, 0.0, 1.0);
					vec3 f0 = mix(vec3(0.04), baseColor, material.x);
					vec3 fresnel = f0 + (vec3(1.0) - f0) * pow(1.0 - nDotV, 5.0);
					vec3 reflection = textureLod(sceneColor, hitUV, 0.0).rgb;
					if (finiteVector(reflection))
						imageStore(outputImage, pixel, vec4(mix(base.rgb, reflection,
							clamp(fresnel * confidence, 0.0, 1.0)), base.a));
					return;
				}
			}
		}
		previousValid = valid;
		previousDistance = distance;
		if (valid) previousDifference = difference;
	}
}
