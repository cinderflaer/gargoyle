<p align="center">
  <img src="docs/assets/gargo-header.svg" alt="GARGO" width="100%">
</p>

<p align="center">
  <a href="#build-from-source"><img src="https://img.shields.io/badge/Gecko-164.0a1-e51e3b?style=flat-square" alt="Gecko 164.0a1"></a>
  <a href="/flake.nix"><img src="https://img.shields.io/badge/zlib--ng-2.3.3-e51e3b?style=flat-square" alt="zlib-ng 2.3.3"></a>
  <a href="/config/mozconfig.gargo"><img src="https://img.shields.io/badge/x86--64--v3-ThinLTO-b8142c?style=flat-square" alt="x86-64-v3 ThinLTO"></a>
  <!-- BLOOD-STATS:START -->
  <a href="https://github.com/cinderflaer/octopus"><img src="https://img.shields.io/badge/Blood-1.93%25-e51e3b?style=flat-square" alt="Pure Blood 1.93% (production LOC, excludes tests)"></a>
  <a href="https://github.com/cinderflaer/octopus"><img src="https://img.shields.io/badge/Blood%20LOC-653,114-b8142c?style=flat-square" alt="653,114 production lines of Pure Blood (excludes tests)"></a>
  <!-- BLOOD-STATS:END -->
  <a href="/LICENSE"><img src="https://img.shields.io/badge/License-MIT%20%2F%20MPL--2.0-3a7ca5?style=flat-square" alt="MIT / MPL-2.0"></a>
</p>

<p align="center">
  <a href="#benchmarks">Benchmarks</a> ·
  <a href="#architecture">Architecture</a> ·
  <a href="#simd-upgrades--cleanup">SIMD &amp; Cleanup</a> ·
  <a href="#build-from-source">Build</a> ·
  <a href="docs/cleanup.md">Cleanup Report</a> ·
  <a href="https://github.com/cinderflaer/octopus">Octopus</a>
</p>

<br>

GARGO strips Mozilla CI, docs, mobile, and test bloat from Gecko `164.0a1` and builds it with `zlib-ng 2.3.3`, `-O3` (guarded `-march=x86-64-v3`), ThinLTO, SQLite mmap, a `SIGRT62` forkserver guard, optional Chrome-style reload caching (`fireblood.cache.smart_reload`), and Pure-Blood subsystems from [`libfireblood_gecko`](https://github.com/cinderflaer/octopus) wired into `netwerk/`, `dom/`, `security/`, `intl/`, and `image/`.

<table width="100%">
  <tr>
    <td width="25%" valign="top">
      <strong>2.45× Faster Warm Start</strong><br>
      Cuts warm startup from <code>1,496 ms</code> to <code>611 ms</code> (<code>-59.1%</code>) and cold startup from <code>1,637 ms</code> to <code>1,017 ms</code> (<code>-37.8%</code>).
    </td>
    <td width="25%" valign="top">
      <strong>-36.8% Lower 8-Tab PSS</strong><br>
      Drops 8-tab PSS from <code>1,022.5 MiB</code> to <code>646.0 MiB</code>. A single <code>fireblood-d --once</code> pass trims another <code>-28.6%</code> (<code>604.7 -&gt; 431.8 MiB</code>).
    </td>
    <td width="25%" valign="top">
      <strong>Bit-Exact SIMD Pipeline</strong><br>
      Replaces scalar zlib with bundled <code>zlib-ng 2.3.3</code>, builds SQLite at <code>-O3</code> with <code>256 MiB</code> mmap, and compiles with <code>-O3 -march=x86-64-v3 -flto=thin</code>.
    </td>
    <td width="25%" valign="top">
      <strong>228,952+ Dead Files Cut</strong><br>
      Removes <code>~1.69 GiB</code> of Taskcluster, WPT, mobile, docs, and dead root configs from the upstream Gecko tree.
    </td>
  </tr>
</table>

---

## Benchmarks

Quiet 3-run headless comparison using isolated temp profiles on Linux `x86_64` (historical baseline: Stock Waterfox `6.7.5` vs Fireblood `0.1.10` / Octopus running compiled GARGO `164.0a1`):

| Metric | Stock Waterfox `6.7.5` | Fireblood `0.1.10` / GARGO `164.0a1` | Delta |
| --- | ---: | ---: | ---: |
| Cold startup (Marionette ready) | `1,637 ms` | `1,017 ms` | **`-37.8%`** |
| Warm startup (Marionette ready) | `1,496 ms` | `611 ms` | **`-59.1%` (2.45×)** |
| 8-tab burst PSS | `1,022.5 MiB` | `646.0 MiB` | **`-36.8%`** |
| Live `fireblood-d --once` PSS drop | n/a | `604.7 -> 431.8 MiB` | **`-28.6%` (`-172.9 MiB`)** |
| `example.com` warm load | `30.7 ms` | `12.4 ms` | **`-59.5%`** |
| Hacker News cold load | `1,073 ms` | `849 ms` | **`-20.9%`** |
| GitHub cold load | `849 ms` | `494 ms` | **`-41.8%`** |
| GitHub cold `DOMContentLoaded` | baseline | **`-50.6%`** | **`-50.6%`** |

`10/10` forkserver content children map `libbloodalloc.so` and keep `SigCgt` bit `61` (`SIGRTMAX-2`, signal `62`) alive thanks to the `#ifdef MOZ_FIREBLOOD_GECKO` guard in `security/sandbox/linux/launch/SandboxLaunch.cpp`.

---

## Architecture

<p align="center">
  <img src="docs/assets/gargo-architecture.svg" alt="GARGO Architecture" width="100%">
</p>

### Pure-Blood `libfireblood_gecko` Subsystems

`toolkit/library/build/moz.build` links `libfireblood_gecko.a` into `libxul.so` directly (without `--whole-archive`, so LLD `--gc-sections` dead-strips uncalled `fb_*` symbols) behind `MOZ_FIREBLOOD_GECKO=1`. Guarded C++ seams call directly into the Pure-Blood `v0.0.30` library:

| Subsystem | Gecko Seam | Design & Measured Result |
| --- | --- | --- |
| `surface_cache` | `image/SurfaceCache.cpp` | 16-shard RGBA8/BGRA8 cache with zstd hot/cold tiering and `munmap`/`MADV_DONTNEED` page return. Mixed 64×1080p PSS: `566.8 -> 180.4 MiB` (`-68.2%`, `3.06×`). |
| `cache2_slab` | `netwerk/cache2/CacheStorageService.cpp` | Single `1 GiB` mmap LRU ringbuffer HTTP disk cache, `<= 3 MiB` fixed index, CRC64-verified 64 B slot headers, 3-phase crash recovery. `10k` unsynced writes in `389 ms` vs `8,229 ms` per-file FS. |
| `http_url` | `netwerk/protocol/http/nsHttpResponseHead.cpp` | Zero-allocation (`@budget(max_heap_allocs: 0)`) RFC 3986 URL, RFC 9110 HTTP/1.1 response-head, and MIME parsers. `417 / 657 / 1,290 MB/s`, `10k/10k` fuzz inputs rejected. |
| `dns_cache` | `netwerk/dns/nsHostResolver.cpp` | 16-shard fixed-cap TTL+grace DNS cache with O(1) wake/network-change epoch invalidation and stall detection. `25-27 ns/op` lookup. |

---

## SIMD Upgrades & Cleanup

- **`zlib-ng 2.3.3` compat:** `flake.nix` overrides `zlib-ng` with `withZlibCompat = true` and `mozconfig.gargo` passes `--with-system-zlib`. The portable tarball bundles the dereferenced `libz.so.1` with `RUNPATH: [$ORIGIN]` and zero `/nix/store/` leaks.
- **Compiler & linker tuning:** Clang 23, LLD, `-O3 -march=x86-64-v3`, `--enable-lto=cross,thin` bounded with `-Wl,--thinlto-jobs=4` to fit inside `30 GiB` host RAM, and `--enable-rust-simd`.
- **SQLite & zstd:** `third_party/sqlite3/src/moz.build` enables `-O3` on non-debug builds plus `SQLITE_DEFAULT_MMAP_SIZE=268435456` (`256 MiB`). `third_party/zstd/moz.build` turns on `huf_decompress_amd64.S` preprocessing for `clang-cl` on Windows `x86_64`.
- **Smart reload caching (`fireblood.cache.smart_reload`):** Enabled by default in `modules/libpref/init/StaticPrefList.yaml` and checked in `netwerk/protocol/http/nsHttpChannel.cpp`. On normal reloads (`VALIDATE_ALWAYS` without `LOAD_BYPASS_CACHE` / `LOAD_FRESH_CONNECTION`), HTML documents are still revalidated, while fresh non-`no-cache` / non-`must-revalidate` static subresources (scripts, stylesheets, fonts, images) and immutable assets are served directly from cache to avoid serial `304` round-trips. Set `fireblood.cache.smart_reload = false` to restore strict Gecko reload revalidation.
- **Forkserver signal preservation:** `security/sandbox/linux/launch/SandboxLaunch.cpp` skips resetting signal `62` (`SIGRTMAX-2`) when `MOZ_FIREBLOOD_GECKO` is defined so `fireblood-d` keeps `smart-pageout` working on forkserver children.
- **Tree cleanup:** Waves 1 through 3 plus root cleanup removed `228,952+` dead files (`~1.69 GiB`) across `taskcluster/`, `docs/`, `testing/web-platform/`, `mobile/`, `third_party/webkit/`, dead perf/CI harnesses, Gradle/Android files, and upstream editor configs. See [`docs/cleanup.md`](docs/cleanup.md) for the full inventory.

---

## Repository Layout

```text
config/    mozconfig.gargo*, audit_gargo_hooks.py, and offline pgo-corpus/
docs/      cleanup inventory and README SVG assets
engine/    stripped Gecko 164.0a1 source tree (mach, Cargo, moz.build, C++/Rust)
flake.nix  reproducible NixOS devShell
Makefile   configure, build, package, pgo-build, pgo-clean, and audit-hooks targets
```

## Build from Source

Requires Nix with flakes enabled on Linux `x86_64` (`flake.nix` supplies Clang 23, LLD, LLVM, libclang, Rust, cbindgen, NASM, Node.js, Python 3, GTK3, and `zlib-ng 2.3.3`):

```sh
git clone https://github.com/cinderflaer/gargo.git
cd gargo

# Enter the reproducible devShell (sets CC, CXX, AS, LIBCLANG_PATH, MOZCONFIG, PKG_CONFIG_PATH)
nix develop

# Configure (detects zlib-ng 2.3.3 compat and MOZ_FIREBLOOD_GECKO=1)
make configure

# Audit Pure-Blood C++ engine hooks (zero mach build)
make audit-hooks

# Build with 8 jobs (ThinLTO jobs capped at 4 for 30 GiB hosts) and package
make build
make package

# Optional 2-pass offline LLVM PGO build (defaults: PGO_SECONDS=60, auto-probes llvm-profdata*)
make pgo-build PGO_SECONDS=60 LLVM_PROFDATA=llvm-profdata-20
```

`make package` writes `engine/obj-gargo/dist/gargo-<ver>-linux-x86_64.tar.xz` (`93 MiB`). Prebuilt portable releases are published under [Octopus releases](https://github.com/cinderflaer/octopus/releases).

---

## License

GARGO tooling, build configs, C++ adapter seams, and documentation are licensed under the [MIT License](LICENSE). Upstream Gecko source code under `engine/` retains its original MPL-2.0 license.
