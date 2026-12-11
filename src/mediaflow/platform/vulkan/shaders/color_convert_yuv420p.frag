#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex_y;
layout(set = 0, binding = 1) uniform sampler2D tex_u;
layout(set = 0, binding = 2) uniform sampler2D tex_v;

layout(push_constant) uniform ColorConvertPC {
  float y_offset;
  float y_scale;
  float r_v;
  float g_u;
  float g_v;
  float b_u;
  float chroma_scale;
  uint flags;
  vec4 gamut_row0;
  vec4 gamut_row1;
  vec4 gamut_row2;
} pc;

vec2 apply_orientation_uv(vec2 uv) {
  uint rot = pc.flags & 3u;
  vec2 src = uv;
  if (rot == 1u) {
    src = vec2(uv.y, 1.0 - uv.x);
  } else if (rot == 2u) {
    src = vec2(1.0 - uv.x, 1.0 - uv.y);
  } else if (rot == 3u) {
    src = vec2(1.0 - uv.y, uv.x);
  }
  if ((pc.flags & 4u) != 0u) {
    src.x = 1.0 - src.x;
  }
  return src;
}

float srgb_to_linear_ch(float v) {
  return (v <= 0.04045) ? (v / 12.92) : pow((v + 0.055) / 1.055, 2.4);
}

float linear_to_srgb_ch(float v) {
  return (v <= 0.0031308) ? (v * 12.92) : (1.055 * pow(v, 1.0 / 2.4) - 0.055);
}

vec3 maybe_apply_gamut(vec3 rgb) {
  rgb = clamp(rgb, 0.0, 1.0);
  if ((pc.flags & 8u) == 0u) {
    return rgb;
  }
  vec3 lin = vec3(srgb_to_linear_ch(rgb.r), srgb_to_linear_ch(rgb.g), srgb_to_linear_ch(rgb.b));
  vec3 mapped = vec3(dot(pc.gamut_row0.xyz, lin),
                     dot(pc.gamut_row1.xyz, lin),
                     dot(pc.gamut_row2.xyz, lin));
  mapped = clamp(mapped, 0.0, 1.0);
  return vec3(linear_to_srgb_ch(mapped.r),
              linear_to_srgb_ch(mapped.g),
              linear_to_srgb_ch(mapped.b));
}

void main() {
  vec2 uv = apply_orientation_uv(v_uv);
  float y_raw = texture(tex_y, uv).r;
  float u_raw = texture(tex_u, uv).r;
  float v_raw = texture(tex_v, uv).r;
  float y = (y_raw - pc.y_offset) * pc.y_scale;
  float cb = (u_raw - (128.0 / 255.0)) * pc.chroma_scale;
  float cr = (v_raw - (128.0 / 255.0)) * pc.chroma_scale;
  vec3 rgb = vec3(y + pc.r_v * cr,
                  y + pc.g_u * cb + pc.g_v * cr,
                  y + pc.b_u * cb);
  out_color = vec4(maybe_apply_gamut(rgb), 1.0);
}
