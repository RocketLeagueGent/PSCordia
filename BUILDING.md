# Building PSCordia

Date: 2026-12-29

Two build paths exist: host builds (shared logic + tests) and PS4 builds (OpenOrbis toolchain inside Docker). Neither build has been completed successfully in this session; the local limitations are recorded at the end.

## 1. PS4 build (production target)

Requirements:

- Docker Desktop/Engine with Linux containers.
- The repository's `Dockerfile` stages: `base` (Arch Linux + PacBrew + OpenOrbis + PS4 portlibs) and `with-dave` (adds libdave + mlspp + OpenSSL for DAVE).
- Internet access for Docker image build and Portlib downloads.

From Linux/macOS shell:

```bash
./scripts/build_pkg.sh              # base build, output under build-ps4
./scripts/build_pkg.sh --with-dave  # DAVE-enabled build, output under build-ps4-dave
./scripts/build_pkg.sh --clean --with-dave
```

From Windows PowerShell:

```powershell
.\scripts\build_pkg.ps1 -WithDave
.\scripts\build_pkg.ps1 -WithDave -Clean
```

The scripts build the image (`pscordia-builder:base` or `pscordia-builder:with-dave`) and run inside it:

```bash
openorbis-cmake -B build-ps4[-dave] -G Ninja -DCMAKE_BUILD_TYPE=Release -DPSCORDIA_ENABLE_DAVE=<OFF|ON>
cmake --build build-ps4[-dave] -j$(nproc)
```

Expected artifacts (CMake targets):

- `pscordiad` / `pscordiad_self` and `pscordia_audio.prx` — daemon `PSCD00002`.
- `pscordia_ui` (`add_self` + `add_pkg`) — PKG `PSCD00001`, app version `01.61` unless `-DPSCORDIA_APP_VER` overrides it.
- Daemon product is the `gdd` 12 MB FMEM image bundled in the PKG.

CI reference: `.github/workflows/build-ps4.yml` builds the same Docker targets with Ninja. Use `--with-dave` for Go Live voice/stream, since broadcasting is DAVE-gated (`PSCORDIA_ENABLE_DAVE=ON`).

Installation on the console is unchanged from PSCordia's existing flow: install the PKG, enable the daemon from `[L3] Settings`, reboot once. This work did not alter packaging scripts or the toolchain.

## 2. Host tests

CI runs on Ubuntu (`.github/workflows/build-ps4.yml`). Required packages:

```bash
sudo apt-get install -y cmake ninja-build g++ nlohmann-json3-dev pkg-config \
  libsodium-dev libopus-dev libmbedtls-dev libpng-dev libsdl2-dev \
  libcurl4-openssl-dev libavcodec-dev libswscale-dev libavutil-dev
```

Configure and build:

```bash
cmake -B build-host-tests -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPSCORDIA_BUILD_TESTS=ON
cmake --build build-host-tests -j"$(nproc)"
ctest --test-dir build-host-tests --output-on-failure
```

ThreadSanitizer variant (CI):

```bash
cmake -B build-host-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DPSCORDIA_BUILD_TESTS=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -Werror=return-type"
cmake --build build-host-tsan -j"$(nproc)"
ctest --test-dir build-host-tsan --output-on-failure
```

The host tests compile `pscordia_shared`, `tests/test_core.cpp`, the voice/stream/DAVE modules, capture, the audio PRX test build and FFmpeg/SDL2 pieces. They do **not** exercise real PS4 Avcap, VCE, or Discord servers.

CMake options that matter:

- `PSCORDIA_BUILD_TESTS=ON` — host tests only (ignored on PS4 builds).
- `PSCORDIA_ENABLE_DAVE=ON` — DAVE link for PS4 builds.
- `PSCORDIA_BUILD_DEMO_RENDER=ON` — optional SDL2 showcase renderer.

## 3. Changes made for 720p30

Only shared source files changed (config, UI labels/cycle, capture request fps/PTS, stream engine defaults, tests, example config). No new dependency, CMake target, toolchain flag, or build script was required. The Docker/OpenOrbis build definition is untouched.

## 4. Local build attempt in this session

- CMake exists at `C:\Program Files\CMake\bin\cmake.exe`.
- Docker is not installed, so neither PS4 build script can run.
- Visual Studio 2022 Build Tools exists (`...\BuildTools\VC\Auxiliary\Build\vcvars64.bat`), but no `g++`/`clang++`/`ninja`/`make` was found.
- A standalone syntax check using `cl /std:c++17 /EHsc /Zs /Iinclude src\core\config.cpp` failed immediately with `fatal error C1083: Cannot open include file: 'nlohmann/json.hpp'`.
- The host test config requires pkg-config packages (libsodium, opus, libpng, SDL2, libcurl, FFmpeg) and mbedTLS headers/libs plus nlohmann_json; these are not present in the local Windows environment.

**Result: no successful compile or test run in this session.** A Linux host or WSL with the packages above, or Docker for the PS4 build, is required. Do not claim the 720p30 edits compile until one of those builds is observed to pass.
