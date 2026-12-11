#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(push_constant) uniform ComposePC {
  vec4 col0;
  vec4 col1;
  vec4 col2;
  vec4 col3;
  vec2 src_size;
  vec2 dst_size;
  float opacity;
  uint multiply_mode;
  uint pad0;
  uint pad1;
} pc;

void main() {
  vec4 c = texture(tex, v_uv);
  float a = clamp(c.a * pc.opacity, 0.0, 1.0);
  if (pc.multiply_mode != 0u) {
    out_color = vec4(mix(vec3(1.0), c.rgb, a), 1.0);
    return;
  }
  out_color = vec4(c.rgb, a);
}
