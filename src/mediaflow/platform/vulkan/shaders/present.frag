#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(push_constant) uniform PresentPC {
  vec4 rect_norm;
  uint apply_gamut;
  uint is_overlay;
  uint pad0;
  uint pad1;
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
} pc;

float srgb_to_linear_ch(float v) {
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float linear_to_srgb_ch(float v) {
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

void main() {
  vec4 c = texture(tex, v_uv);
  if (pc.is_overlay != 0u) {
    out_color = c;
    return;
  }
  vec3 rgb = clamp(c.rgb, 0.0, 1.0);
  if (pc.apply_gamut != 0u) {
    vec3 lin = vec3(srgb_to_linear_ch(rgb.r), srgb_to_linear_ch(rgb.g), srgb_to_linear_ch(rgb.b));
    vec3 mapped = vec3(dot(pc.gamut_row0.xyz, lin),
                       dot(pc.gamut_row1.xyz, lin),
                       dot(pc.gamut_row2.xyz, lin));
    mapped = clamp(mapped, 0.0, 1.0);
    rgb = vec3(linear_to_srgb_ch(mapped.r),
               linear_to_srgb_ch(mapped.g),
               linear_to_srgb_ch(mapped.b));
  }
  out_color = vec4(rgb, 1.0);
}
