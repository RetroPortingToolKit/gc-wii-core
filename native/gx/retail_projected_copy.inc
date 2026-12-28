// SPDX-License-Identifier: MIT
extern "C" u32 gcnllr_retail_projected_copies(float* sx,float* sy);

extern "C" float gcnllr_retail_leaf_scale();

static Mat3x4<float> projected_copy_matrix(u32 slot, float sx, float sy) {
  auto matrix = g_gxState.texMtxs[slot];
  float m[3][4];
  static_assert(sizeof(matrix) == sizeof(m));
  std::memcpy(m, &matrix, sizeof(m));
  // A leaf uses a 2x4 generator (implicit Q=1). Narrow its sampling
  // interval by the same factor as the paper so the scene stays at its
  // rendered scale when the leaf becomes flat. The third row is unused.
  const float leaf = gcnllr_retail_leaf_scale();
  if (leaf != 1.f) {
    for (float& c : m[0]) c *= leaf;
    m[0][3] += .5f * (1.f - leaf);
    std::memcpy(&matrix, m, sizeof(m));
    return matrix;
  }
  // Scale (S/Q, T/Q) about the midpoint while preserving perspective.
  for (int i = 0; i < 4; ++i) {
    m[0][i] = sx * m[0][i] + (1.f - sx) * .5f * m[2][i];
    m[1][i] = sy * m[1][i] + (1.f - sy) * .5f * m[2][i];
  }
  std::memcpy(&matrix, m, sizeof(m));
  return matrix;
}
