# Stand-in XenonRecomp output (tests only)

A tiny hand-written imitation of what XenonRecomp generates into `ppc/`: a
handful of functions, a few imports (implemented and unimplemented), mid-asm
hook calls, an indirect call and the function-mapping table. It contains no
game code.

It lets the runtime build and `acme_selftest` run without the game, on Linux
and Windows (the CI does this):

```sh
cmake -S . -B build-test -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
      -DACME_PPC_DIR=tests/fake_ppc -DACME_BIN_DIR=build-test/bin
cmake --build build-test --target acme_selftest && ./build-test/acme_selftest
```

Never point a real build at this folder: the game executable it produces
does nothing.
