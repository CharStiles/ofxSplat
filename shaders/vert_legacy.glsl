// Adapted from https://github.com/antimatter15/splat
// macOS path (OpenGL 4.1, no compute shaders): one quad per splat, drawn in the
// order sorted on the CPU. This vertex shader culls, projects and colors each splat.
#version 410

in vec3 position;       // quad corner (-2 .. 2), shared by all instances
in float splatIndex;    // per-instance: index of the splat to draw (in sorted order)

// Per-splat geometry: 4 RGBA32F texels per splat
//  T0 : x, y, z, opacity
//  T1 : f_dc r, g, b, sigma0
//  T2 : sigma1, sigma2, sigma3, sigma4
//  T3 : sigma5, 0, 0, 0
uniform samplerBuffer splatGeom;

// Per-splat SH: 6 RGBA32UI texels per splat (48 half floats, RGB-interleaved)
uniform usamplerBuffer splatSH;

out vec4 vColor;
out vec2 vPosition;

uniform mat4 projection, view;  // view includes the model matrix
uniform vec2 focal;             // focal length in pixels
uniform vec2 viewport;          // viewport size in pixels
uniform vec3 cam_pos;           // camera position in model space

// Color grading controls
uniform vec3  tint;
uniform float brightness;
uniform float contrast;
uniform float saturation;
uniform float temperature;
uniform float alphaScale;

uniform float splatScale;       // 1 = original size
uniform float maxSplatSize;     // world units, 0 = off
uniform bool antiAliased;       // opacity compensation for anti-aliased training data
uniform bool legacyShOrder;     // debug: reproduce the original SH ordering bug

// Must match kPositionScale in ofxSplat.cpp
const float scaler = 300.0;

// Decode an IEEE 754 half float stored in the low 16 bits (GLSL 4.10 has no unpackHalf2x16)
float halfToFloat(uint h) {
	uint s = (h >> 15u) & 1u;
	uint e = (h >> 10u) & 31u;
	uint m = h & 1023u;
	float v;
	if (e == 0u) {
		v = float(m) * exp2(-24.0);                       // zero / subnormal
	} else if (e == 31u) {
		v = 65504.0;                                      // inf / NaN -> clamp
	} else {
		v = (1.0 + float(m) / 1024.0) * exp2(float(e) - 15.0);
	}
	return (s == 1u) ? -v : v;
}

const float SH_C0 = 0.28209479177387814;
const float SH_C1 = 0.4886025119029199;
const float SH_C2[5] = float[5](
	1.0925484305920792,
	-1.0925484305920792,
	0.31539156525252005,
	-1.0925484305920792,
	0.5462742152960396
);
const float SH_C3[7] = float[7](
	-0.5900435899266435,
	2.890611442640554,
	-0.4570457994644658,
	0.3731763325901154,
	-0.4570457994644658,
	1.445305721320277,
	-0.5900435899266435
);

vec3 evalSH(uint idx, vec3 dc, vec3 dir) {
	// Unpack the 48 half floats
	float f[48];
	for (int t = 0; t < 6; ++t) {
		uvec4 u = texelFetch(splatSH, int(idx) * 6 + t);
		for (int c = 0; c < 4; ++c) {
			f[(t * 4 + c) * 2 + 0] = halfToFloat(u[c] & 0xFFFFu);
			f[(t * 4 + c) * 2 + 1] = halfToFloat(u[c] >> 16u);
		}
	}

	vec3 sh[16];
	sh[0] = dc;
	for (int k = 0; k < 15; ++k) {
		if (!legacyShOrder) {
			sh[k + 1] = vec3(f[k * 3 + 0], f[k * 3 + 1], f[k * 3 + 2]);
		} else {
			// Legacy bug: original f_rest[j] (j = ch*15 + m) is stored at f[m*3 + ch]
			vec3 v;
			for (int c = 0; c < 3; ++c) {
				int j = k * 3 + c;
				v[c] = f[(j % 15) * 3 + (j / 15)];
			}
			sh[k + 1] = v;
		}
	}

	float x = dir.x;
	float y = dir.y;
	float z = dir.z;

	vec3 result = SH_C0 * sh[0];

	// degree 1
	result += SH_C1 * (-y * sh[1] + z * sh[2] - x * sh[3]);

	float xx = x * x;
	float yy = y * y;
	float zz = z * z;
	float xy = x * y;
	float xz = x * z;
	float yz = y * z;

	// degree 2
	result +=
		SH_C2[0] * xy * sh[4] +
		SH_C2[1] * yz * sh[5] +
		SH_C2[2] * (2.0 * zz - xx - yy) * sh[6] +
		SH_C2[3] * xz * sh[7] +
		SH_C2[4] * (xx - yy) * sh[8];

	// degree 3
	result +=
		SH_C3[0] * y * (3.0 * xx - yy) * sh[9] +
		SH_C3[1] * xy * z * sh[10] +
		SH_C3[2] * y * (4.0 * zz - xx - yy) * sh[11] +
		SH_C3[3] * z * (2.0 * zz - 3.0 * xx - 3.0 * yy) * sh[12] +
		SH_C3[4] * x * (4.0 * zz - xx - yy) * sh[13] +
		SH_C3[5] * z * (xx - yy) * sh[14] +
		SH_C3[6] * x * (xx - 3.0 * yy) * sh[15];

	return max(result + 0.5, vec3(0.0));
}

vec3 applyColorGrading(vec3 c) {
	// temperature: shift toward orange (warm) or blue (cool)
	c += vec3(temperature, 0.0, -temperature) * 0.5;

	// tint
	c *= tint;

	// brightness / contrast (pivot at mid gray)
	c = (c - 0.5) * contrast + 0.5 + brightness;

	// saturation (Rec.709 luminance)
	float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
	c = mix(vec3(luma), c, saturation);

	return clamp(c, 0.0, 1.0);
}

void cull() {
	// Move the vertex outside the clip volume so the quad is not drawn
	gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
	vColor = vec4(0.0);
	vPosition = vec2(0.0);
}

void main() {
	uint idx = uint(splatIndex + 0.5);
	int base = int(idx) * 4;
	vec4 t0 = texelFetch(splatGeom, base + 0);
	vec4 t1 = texelFetch(splatGeom, base + 1);
	vec4 t2 = texelFetch(splatGeom, base + 2);
	vec4 t3 = texelFetch(splatGeom, base + 3);

	float a = t0.w * alphaScale;
	if (a < 1.0 / 255.0) { cull(); return; }   // nearly transparent

	float sigma0 = t1.w;
	float sigma1 = t2.x;
	float sigma2 = t2.y;
	float sigma3 = t2.z;
	float sigma4 = t2.w;
	float sigma5 = t3.x;

	// Oversized splats (optional)
	if (maxSplatSize > 0.0) {
		float size = sqrt(max(sigma0, max(sigma3, sigma5))) * scaler;
		if (size > maxSplatSize) { cull(); return; }
	}

	// ---- Frustum / behind-the-camera test ----
	vec3 cen = t0.xyz * scaler;
	vec4 cam = view * vec4(cen, 1.0);
	vec4 pos2d = projection * cam;
	float clip = 1.2 * pos2d.w;
	if (pos2d.w <= 0.0 || pos2d.z < -clip || pos2d.x < -clip || pos2d.x > clip || pos2d.y < -clip || pos2d.y > clip) {
		cull();
		return;
	}

	// ---- 2D covariance (EWA splatting) ----
	mat3 Vrk = mat3(sigma0, sigma1, sigma2,
	                sigma1, sigma3, sigma4,
	                sigma2, sigma4, sigma5);

	mat3 J = mat3(
		focal.x / cam.z, 0., -(focal.x * cam.x) / (cam.z * cam.z),
		0., -focal.y / cam.z, (focal.y * cam.y) / (cam.z * cam.z),
		0., 0., 0.
	);

	mat3 T = transpose(mat3(view)) * J;
	mat3 cov2d = transpose(T) * Vrk * T;

	// Low-pass filter: dilate by 0.3 px^2. cov2d is in units of (pixels / scaler)^2.
	float det0 = cov2d[0][0] * cov2d[1][1] - cov2d[0][1] * cov2d[0][1];
	float dilation = 0.3 / (scaler * scaler);
	cov2d[0][0] += dilation;
	cov2d[1][1] += dilation;
	float det1 = cov2d[0][0] * cov2d[1][1] - cov2d[0][1] * cov2d[0][1];

	// Anti-aliased data: compensate opacity for the dilation (Mip-Splatting style)
	if (antiAliased) {
		a *= sqrt(max(det0 / det1, 0.0));
		if (a < 1.0 / 255.0) { cull(); return; }
	}

	float mid = (cov2d[0][0] + cov2d[1][1]) / 2.0;
	float radius = length(vec2((cov2d[0][0] - cov2d[1][1]) / 2.0, cov2d[0][1]));
	float lambda1 = mid + radius;
	float lambda2 = mid - radius;
	if (lambda2 < 0.0) { cull(); return; }   // degenerate

	vec2 diagonalVector = normalize(vec2(-cov2d[0][1], lambda1 - cov2d[0][0]));

	// Limit the on-screen size to 1024 px (axes are in units of pixels / scaler)
	float maxAxis = 1024.0 / scaler;
	vec2 majorAxis = min(sqrt(2.0 * lambda1), maxAxis) * diagonalVector;
	vec2 minorAxis = min(sqrt(2.0 * lambda2), maxAxis) * vec2(diagonalVector.y, -diagonalVector.x);

	vec2 axis1 = majorAxis * (scaler * 2.0 * splatScale) / viewport;
	vec2 axis2 = minorAxis * (scaler * 2.0 * splatScale) / viewport;
	vec2 center = pos2d.xy / pos2d.w;

	// ---- Color ----
	vec3 dir = normalize(cen - cam_pos);
	vec3 col = applyColorGrading(evalSH(idx, t1.xyz, dir));

	vColor = vec4(col, clamp(a, 0.0, 1.0));
	vPosition = position.xy;
	gl_Position = vec4(center + position.x * axis1 + position.y * axis2, 0.0, 1.0);
}
