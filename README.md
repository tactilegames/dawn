# Tactile's Dawn fork

Google's [Dawn](https://dawn.googlesource.com/dawn) (WebGPU) with fixes upstream has not taken yet,
most of them to its OpenGL ES backend, and builds for Android, Apple (iOS and macOS xcframework),
Linux x64, macOS (arm64 and x64), Windows x64, and headers.

## Branches

- `gles/<first 8 of the upstream revision>`: Google's Dawn at that revision, followed by our fixes,
  accompanying tests where Dawn's suites can cover them (some fixes span multiple commits), and the
  release tooling. One branch per upstream revision the engine pins; older branches stay as they
  are, so every release can be rebuilt. Start with `tactile/README.md` on the newest branch.
- `master`: this README and Dawn's `LICENSE`.

## Releases

A pull request into a `gles/*` branch builds every platform (Android ABIs + headers, Apple
xcframework, Linux x64, macOS arm64 and x64, Windows x64) and runs the indirect-draw end2end tests
listed in `tactile/release.json` (`windowsTests`) on Windows' software adapter (WARP, D3D12 and
D3D11). A merge that leaves the branch with changes to Dawn itself (not only the tooling), other
than one changing only `tactile/*.md`, publishes the merged commit as [release](../../releases)
`dawn-<first 8>-tactile.<n>` (Android-only releases before that were named
`dawn-android-<first 8>-gles.<n>`; the count continues; `tactile.4` added Windows x64 and
`tactile.5` added the remaining platforms so every platform comes from one release). A release is
never replaced. The current workflow (since `dawn-9de0fd67-tactile.5`) publishes all platform
archives in every release, matching Google's filenames and layouts with a `licenses/` folder in
each archive (in the asset names below, `<rev>` is the full 40-character upstream Dawn commit from
`tactile/release.json`):

- `dawn-android-<rev>.tar.gz`:
  - `arm64-v8a/`, `armeabi-v7a/`, `x86/`, `x86_64/`: the static `libwebgpu_dawn.a` for each ABI,
    built with Dawn's own mobile CMake recipe (android-26)
  - `patches/`: our changes on top of `<rev>`, as `git format-patch` files
  - `licenses/`: Dawn's license and the license notices of every third-party component compiled into
    the libraries
- `dawn-headers-<rev>.tar.gz`: `cmake --install` of the `arm64-v8a` mobile build, matching Google's
  layout (`dawn-headers/include/`, plus its `lib/` and CMake config), plus `licenses/`
- `dawn-apple-<rev>.xcframework.tar.gz`: Apple xcframework (iOS arm64, iOS simulator universal
  arm64/x86_64, macOS universal arm64/x86_64), built with Dawn's mobile-apple recipe, plus
  `licenses/`
- `Dawn-<rev>-ubuntu-latest-Release.tar.gz`: Linux x64 built inside `dockcross/manylinux_2_28-x64`
  (glibc 2.28) with GCC and Dawn's CI recipe, including `include/` and `licenses/`
- `Dawn-<rev>-macos-latest-Release.tar.gz` (arm64) and `Dawn-<rev>-macos-15-intel-Release.tar.gz`
  (x64): built with clang (`MACOSX_DEPLOYMENT_TARGET=13.0`) and Dawn's CI recipe, including
  `include/` and `licenses/`
- `Dawn-<rev>-windows-latest-Release.tar.gz`: built on `windows-latest` with Dawn's CI recipe and
  MSVC 14.44 (so any MSVC from 14.44 on links it), including `include/` and `licenses/`
- `SHA256SUMS`
- `LICENSE`: Dawn's license

Each desktop archive includes its own headers (`include/`). For Android and the Apple xcframework,
use `dawn-headers-<rev>.tar.gz` from the same release when it ships one, or Google's
`dawn-headers-<rev>.tar.gz` for the same upstream revision (older tags before
`dawn-9de0fd67-tactile.5` do not ship a headers archive; the fixes change no public header).

## The fixes

| Fix | Backends | Since |
|---|---|---|
| Keep the swapchain's blit framebuffer across presents. Some drivers (PowerVR GE8320) block in `glDeleteFramebuffers` until the GPU has finished the frame. | OpenGL ES, OpenGL (EGL) | `gles.1` |
| Upload tightly packed compressed textures in whole images (batching contiguous 3D/array layers into one call when they fit in `GLsizei`, otherwise one image per call) instead of one call per block row. | OpenGL ES | `gles.1` |
| Lazy-clear each mip level with its own row pitch. | OpenGL ES, OpenGL | `gles.1` |
| Reuse a direct Dispatch's synchronization scope when its bind groups and resource table repeat, and forget the cached scope when the compute pass ends. | all | `gles.2` |
| Let an Android swapchain draw eligible render passes and resolves straight into its window, behind the device toggle `gl_draw_swapchain_into_window`. It applies only when the surface's usage is at most RenderAttachment and CopySrc; with any other usage the toggle has no effect and frames present upright as usual. When active, eligible passes draw directly into the window if its dimensions match the configuration at texture acquisition, while other passes draw into the backing texture and copy 1:1 to the window; frames whose dimensions differ at acquisition use an offscreen texture and blit to the window's size at present. The window shows the frame's rows bottom-up in all active paths, so an app enabling the toggle on such a surface draws its frames mirrored vertically. | OpenGL ES | `gles.3` |
| Offer an sRGB window surface without `EGL_KHR_no_config_context` where `EGL_KHR_gl_colorspace` is present. | OpenGL ES, OpenGL (EGL) | `gles.3` |
| Without validation, look up each rewritten indirect draw's arguments by its own index. D3D12 rewrites only draws whose pipeline reads `vertex_index` or `instance_index`, OpenGL only indexed ones; a pass that also had plain indirect draws read past the rewritten ones and crashed (crbug.com/495489174). The bookkeeping changed in D3D11, D3D12, Metal, Vulkan and OpenGL, the backends that use it; only the listed ones rewrite draws without validation. | D3D12, OpenGL, OpenGL ES | `tactile.4` |
| Without validation, rewrite the indirect draws of a render bundle too: a bundle's draws that needed rewriting were never rewritten, and the backend looked up arguments nobody wrote. | D3D12, OpenGL, OpenGL ES | `tactile.4` |
| Resume direct CPU uploads to host-visible buffers once the staged copy and its host barrier complete. | Vulkan | `tactile.6` |

Each is meant for upstream. Once upstream has them all, this repository stops publishing.

## License

Dawn is BSD-3-Clause, with Apache-2.0 for some of its files; see [LICENSE](LICENSE). Our changes are
offered under the same terms. Third-party components keep their own licenses, listed in each
release's `licenses/` folder.
