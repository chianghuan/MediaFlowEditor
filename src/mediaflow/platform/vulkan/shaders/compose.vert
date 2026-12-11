#version 450

layout(location = 0) out vec2 v_uv;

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
  const vec2 unit[4] = vec2[4](
      vec2(0.0, 0.0),
      vec2(1.0, 0.0),
      vec2(0.0, 1.0),
      vec2(1.0, 1.0)
  );
  vec2 local = unit[gl_VertexIndex] * pc.src_size;
  mat4 m = mat4(pc.col0, pc.col1, pc.col2, pc.col3);
  vec4 dst = m * vec4(local.x, local.y, 0.0, 1.0);
  float ndc_x = (dst.x / pc.dst_size.x) * 2.0 - 1.0;
  float ndc_y = (dst.y / pc.dst_size.y) * 2.0 - 1.0;
  gl_Position = vec4(ndc_x, ndc_y, 0.0, 1.0);
  v_uv = unit[gl_VertexIndex];
}
