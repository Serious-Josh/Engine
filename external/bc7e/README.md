# bc7e (scalar C++ port)

BC7 encoder used by texture import compression (M-13, decision T4).

- Source: https://github.com/BinomialLLC/basis_universal, `encoder/basisu_bc7e_scalar.{h,cpp}`, commit
  3cfae2e50efe7543d4904e92ffc052b935fc7154 (2026-12-02). A plain C++17 port of Binomial's bc7e.ispc (no ISPC, no SIMD).
- Licence: Apache License 2.0 (`LICENSE`, copied from basis_universal). Engine's runtime-notices generation should list it.
- Unmodified. Engine calls it per 4x4 block row from `src/Renderer/TextureCompression.cpp` through `JobPool::ParallelFor`.
