// SPDX-License-Identifier: GPL-3.0-or-later

// The Perf app's two pictures (main.m draws them into a texture for its measurements of the
// GPU, and onto the screen for its frame rate):
//   fill   the whole target covered `layers` times by a pattern of waves, each layer
//          see-through, so every pixel of every layer has to be worked out and blended
//   mesh   a grid of `columns` by `rows` cells of two small triangles each, their corners
//          moved by a wave: work for the vertex stage and the rasteriser
// Both make their corners from the vertex's number alone, so there is nothing to upload.
#include <metal_stdlib>
using namespace metal;

// As main.m has it.
struct Uniforms {
  float time;  // seconds: moves both pictures
  uint layers;
  uint columns;
  uint rows;
};

struct Corner {
  float4 position [[position]];
  float2 at;    // across the target, 0 to 1
  float shade;  // fill: the layer's number; mesh: the wave's height here
};

// One triangle that covers the target.
constant float2 kWhole[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};

vertex Corner fill_vertex(uint id [[vertex_id]]) {
  Corner out;
  const float2 corner = kWhole[id % 3];
  out.position = float4(corner, 0.0, 1.0);
  out.at = corner * 0.5 + 0.5;
  out.shade = float(id / 3);
  return out;
}

fragment float4 fill_fragment(Corner in [[stage_in]], constant Uniforms& uniforms [[buffer(0)]]) {
  const float2 p = in.at * 6.0 + in.shade * 0.37;
  const float t = uniforms.time + in.shade;
  const float v = sin(p.x + t) + sin(p.y * 1.3 - t * 0.7) + sin((p.x + p.y) * 0.7 + t * 0.5) +
                  sin(length(p - 3.0) * 1.7 - t);
  const float3 colour = 0.5 + 0.5 * cos(float3(0.0, 2.1, 4.2) + v * 1.5);
  return float4(colour, 0.25);
}

vertex Corner mesh_vertex(uint id [[vertex_id]], constant Uniforms& uniforms [[buffer(0)]]) {
  const float2 corners[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1)};
  const uint cell = (id / 6) % (uniforms.columns * uniforms.rows);
  const float2 grid = float2(uniforms.columns, uniforms.rows);
  float2 at = (float2(cell % uniforms.columns, cell / uniforms.columns) + corners[id % 6]) / grid;
  const float wave = sin(at.x * 20.0 + uniforms.time * 2.0) * cos(at.y * 20.0 - uniforms.time);
  at += wave * 0.2 / grid;
  Corner out;
  out.position = float4(at.x * 2.0 - 1.0, 1.0 - at.y * 2.0, 0.0, 1.0);
  out.at = at;
  out.shade = wave;
  return out;
}

fragment float4 mesh_fragment(Corner in [[stage_in]]) {
  const float3 colour = 0.5 + 0.5 * cos(float3(0.0, 2.1, 4.2) + in.shade * 3.0 + in.at.x * 6.0);
  return float4(colour, 0.6);
}
