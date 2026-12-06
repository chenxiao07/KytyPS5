layout(set = 0, binding = 0) uniform sampler2D source_image;

layout(push_constant) uniform Constants {
	vec2 offset;
	vec2 scale;
	float source_peak_pq;
	float target_peak_pq;
	float aberration;
	float dither_step;
	vec2 horizontal_bounds;
	float sdr_white; // SDR white on an HDR output, relative to 10,000 nits
} constants;

vec4 SamplePresentFrame() {
	vec2 uv = (gl_FragCoord.xy - constants.offset) * constants.scale;
	vec4 pixel = textureLod(source_image, uv, 0.0);
	if (constants.aberration > 0.0) {
		float center = (constants.horizontal_bounds.x + constants.horizontal_bounds.y) * 0.5;
		float width = constants.horizontal_bounds.y - constants.horizontal_bounds.x;
		vec2 from_center = uv - vec2(center, 0.5);
		vec2 radius = from_center / vec2(width, 1.0);
		vec2 shift = from_center * (dot(radius, radius) * constants.aberration);
		float half_texel = 0.5 / float(textureSize(source_image, 0).x);
		vec2 left = vec2(constants.horizontal_bounds.x + half_texel, 0.0);
		vec2 right = vec2(constants.horizontal_bounds.y - half_texel, 1.0);
		pixel.r = textureLod(source_image, clamp(uv - shift, left, right), 0.0).r;
		pixel.b = textureLod(source_image, clamp(uv + shift, left, right), 0.0).b;
	}
	return pixel;
}
