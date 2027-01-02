# Graphics: the software Xenos GPU

The game draws the way every Xbox 360 game does: its Direct3D library writes
PM4 command packets into a ring buffer in memory, pokes the GPU's write
pointer register, and the Xenos GPU executes them. The runtime provides that
GPU in software (`runtime/gpu/`), so the game's own D3D code runs unchanged,
and the frames it presents appear in the window.

```
guest D3D ──▶ ring buffer ──▶ command processor ──▶ shaders + rasteriser ──▶ EDRAM
   │            (memory)        (GPU thread)          (worker threads)         │
   └─ VdSwap ─────────────────────────────────────────────────▶ resolve ◀─────┘
                                                                      │
   window ◀── input::SubmitFrame ◀── swap: decode the front buffer ◀──┘
```

## Pieces

| File | What it does |
|---|---|
| `runtime/kernel/video.cpp` | the `Vd*` kernel imports: ring-buffer setup, read-pointer write-back, the interrupt callback, `VdSwap` |
| `runtime/gpu/command_processor.cpp` | GPU thread: watches the write pointer (MMIO `0x7FC80714`), runs type-0/1/2/3 packets, indirect buffers, waits, fences, constant loads, shader uploads, interrupts, vblank |
| `runtime/gpu/shader.cpp` | decodes and interprets Xenos shader microcode: control flow (exec, conditional exec, loops, calls, jumps, predicates), every vector and scalar ALU op, vertex fetch, texture fetch, exports, kills |
| `runtime/gpu/raster.cpp` | draws: index buffers (16/32-bit, restart index), primitive assembly (lists, strips, fans, rectangle lists, quads, lines, points), near-plane clipping, viewport transform, culling, rasterisation with the top-left rule and perspective-correct interpolation, alpha test, depth / stencil, blending, colour masks, MSAA surfaces, 10 MiB EDRAM; resolves (copy to memory, clears); swap |
| `runtime/gpu/texture.cpp` | fetch constants, tiled addressing (`XGAddress2DTiledOffset`), texel formats (8/16/32-bit, float, packed, DXT1/3/5, DXN, DXT3A/5A, CTX1), sign / gamma / swizzle, addressing modes, point and bilinear filtering, 3D and cube textures |

## Options

| | |
|---|---|
| `--gpu-threads <n>` | threads that shade vertices and pixels (default: one per CPU core, minus one) |
| `--gpu-stats` | log frames per second, draws, primitives, pixels and resolves every 5 seconds |
| `ACME_LOG_GPU=1` | log every swap and resolve, and every draw of the first three frames |
| `ACME_SWAP_RB=1` | show red and blue exchanged (if the picture's colours come out swapped) |

## Limitations, honestly

- **Speed.** Everything, including every pixel shader, runs on the CPU in an
  interpreter. On a 4-core machine one full-screen 1280×720 textured,
  blended, depth-tested layer takes about 70 ms (`ACME_GPU_BENCH=1
  ./build/acme_gpu_test` measures yours). A real frame draws several layers,
  so expect low frame rates; more cores help almost linearly. A hardware
  renderer (translating shaders to host GPU code, as Xenia or XenosRecomp
  do) is the way to full speed, and the command processor and register
  handling here are the part it would keep.
- **Textures:** only the base mip level is sampled (no mip-mapping or
  anisotropy), which also makes distant surfaces shimmer.
- **Anti-aliasing:** MSAA render targets are supported as memory layouts,
  but every sample of a pixel gets the same value, so edges are not smoothed.
- **Not emulated:** hierarchical Z, occlusion query results (queries report
  nothing was hidden), tessellation, memexport, polygon offset, the display
  scaler and gamma ramp, YUV and 1-bit texture formats.
- **Unverified against the game.** The GPU is tested against hand-written
  shaders and packets (`tests/gpu_test.cpp`, `tests/selftest.cpp`), not
  against Acme Arsenal itself or real hardware. The first boots with the
  real game will find bugs. Use `ACME_LOG_GPU=1` and docs/CHECKLIST.md 2.8.

## Tests

```sh
cmake --build build --target acme_gpu_test && ./build/acme_gpu_test
```

It covers tiling, number formats, every PM4 packet the command processor
handles, the ring-buffer thread with wrap-around and write-back, shader ALU
ops, predicates, loops with relative addressing, calls and jumps, vertex
fetch formats, texture formats and filtering, and complete draws through the
packet path: depth, stencil, blending, culling, MSAA, 64-bit float targets,
perspective-correct interpolation, near clipping, indexed strips with a
restart index, resolves and presentation. `acme_selftest` runs the `Vd*`
imports through to a presented frame. CI runs both on Linux and Windows.
