# Spike: EL0 JIT engine for Yori (Dynarmic A64 vs Kernarium vs Husk)

Phase 0 spike. Question: which engine runs guest Horizon EL0 code on iOS? Verdict and evidence are in the
Captain's report (`reports/<thread>.md` in the Captain artifacts); this folder holds the reproducible parts.

**Result in one line: GO-WITH-CHANGES on Dynarmic's A64 frontend + arm64 backend (0BSD, Azahar fork), with four
named patches; Kernarium's engine is the fallback; Husk has no CPU engine to reuse.**

Nothing from Dynarmic is vendored here. The patches apply to
`https://github.com/azahar-emu/dynarmic` at `a46601580d5512d324104f985b5f0209dc980ddc` (all 378 `src` files carry
`SPDX-License-Identifier: 0BSD`). Eden's fork is **not** used: 276 of its files are GPL-3.0-or-later.

## Layout

- `harness/` the guest program (`guest.s` -> `guest_code.h`) and `harness.cpp`, one source that builds for x86_64
  macOS (runs on the Mac Pro) and `aarch64-apple-ios` (cross-compiled, links, not run).
- `patches/0002-arm64-external-code-region-txm.patch` the TXM change: the arm64 backend takes a caller-supplied
  RX/RW alias pair instead of allocating its own executable memory, and the spin lock no longer emits code at
  runtime. Builds for `aarch64-apple-ios`. **Not executed** (needs an arm64 device).
- `patches/0001-scratch-emit-only-arm64-on-x86.patch` throwaway: lets the arm64 backend *emit* code on an x86_64
  host and dump it, so the generated arm64 can be inspected. Apply to a pristine tree, never together with 0002.
- `evidence/` harness output and the emitted arm64 for the guest loop.

## Reproduce

Start at the yori repo root; `SPIKE` is this spike directory.

```sh
SPIKE=$PWD/spikes/dynarmic-a64-engine   # from the yori repo root
git clone https://github.com/azahar-emu/dynarmic && cd dynarmic && git checkout a466015
git submodule update --init --depth 1 externals/{oaknut,mcl,fmt,robin-map,xbyak,zydis,zycore}
git apply $SPIKE/patches/0002-arm64-external-code-region-txm.patch      # iOS build only; skip for the x64 run
# Boost headers are required by this fork (icl, variant): pass -DBoost_INCLUDE_DIR=<dir containing boost/>
pip install cmake ninja
# iOS (device) static library, ~1 min:
cmake -S . -B build-ios -G Ninja -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=17.0 -DCMAKE_BUILD_TYPE=Release -DDYNARMIC_TESTS=OFF -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON \
  -DDYNARMIC_WARNINGS_AS_ERRORS=OFF -DDYNARMIC_USE_PRECOMPILED_HEADERS=OFF -DBoost_INCLUDE_DIR=$BOOST -DCMAKE_POLICY_VERSION_MINIMUM=3.5
ninja -C build-ios
# x86_64 macOS build (pristine tree, no patch 0002) for the host-side run:
cmake -S . -B build-x64 -G Ninja -DCMAKE_OSX_ARCHITECTURES=x86_64 ... (same options) && ninja -C build-x64
DYNARMIC_SRC=$PWD $SPIKE/harness/build.sh build-x64 harness-x64 -arch x86_64 && codesign -f -s - harness-x64 && ./harness-x64 50000000
DYNARMIC_SRC=$PWD $SPIKE/harness/build.sh build-ios harness-ios -target arm64-apple-ios17.0 -isysroot $(xcrun --sdk iphoneos --show-sdk-path)
# on an arm64 Mac or device only:   ./harness-ios --alias-jit     (exercises patch 0002 via MAP_JIT + vm_remap)
```

`DYNARMIC_SRC` must point at the Dynarmic checkout. `harness/build.sh` links `libdynarmic.a`, `libmcl.a`, `libfmt.a`
(and Zydis/Zycore for the x64 backend).

## What is and is not verified

Verified here: x64-backend run of T1-T5 (loop+SVC, 4 KiB remap inside 16 KiB host pages, two processes at the same
VAs, code rewrite + `InvalidateCacheRange`, cold translation); arm64-backend and patch 0002 compile and link for
`aarch64-apple-ios`; arm64-backend emitted code for the guest loop read and counted.

**Not verified:** any execution of arm64-backend output, on any device or simulator. The Mac Pro is x86_64, so
neither the iOS simulator nor JIT output can execute arm64 code. Timings in `evidence/run-x64.txt` are for the x64
backend under heavy machine load and say nothing about iOS speed.

Licence: harness and patches are offered under 0BSD to match Dynarmic (Levi to confirm for the repo).
