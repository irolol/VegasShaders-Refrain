# GunFX assets

GunFX used to be a plugin of its own (`GunFX.dll`). It is built into Vegas Shaders: since 1.1.6-test6 (2026-11-28) it is
`src/core/GunFX.h` plus three Vulkan compute passes (`Compute/GunSurface`, `GunSmokeHalf`, `GunVolume`) on the project's DXVK fork,
with its settings in `[Shaders.GunFX.Main]` and `[Shaders.GunFX.Status]`. The player guide is [`docs/GUNFX.md`](../docs/GUNFX.md).

What is left here:

- `assets/Meshes/GunFX/`: the baked NIF smoke effects of the earlier built-in GunFX (2026-11-16 to 1.1.6-test6), vanilla
  `effects\fxlightsmoke.nif` rebuilt with different numbers. No code loads them any more; `tools/check-package.ps1` still expects
  them in the package as `Data\Meshes\GunFX\`.

The old `GunFX.vcxproj`, `config/GunFX.ini.defaults` and `src/gunfx/` were removed (git history has them).
