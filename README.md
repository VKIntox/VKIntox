<p align="center">
  <img src="assets/icon.svg" width="128" alt="VKIntox's logo">
</p>

<h1 align="center">VKIntox</h1>

<p align="center">Linux-first Vulkan PostFX layer with actually functioning depth effects, and lots more features...</p>

<p align="center">
  <a href="https://git.buwryy.net/VKIntox/VKIntox/src/branch/main/VERSION">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/badge/version-v0.3.0_Preview_3.svg?variant=secondary&size=sm&mode=dark&logo=git">
      <img alt="Version" src="https://shieldcn.dev/badge/version-v0.3.0_Preview_3.svg?variant=secondary&size=sm&mode=light&logo=git">
    </picture>
  </a>
  <a href="https://git.buwryy.net/VKIntox/VKIntox/releases">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://badge.buwryy.net/vkintox/release.svg?mode=dark">
      <img alt="Release" src="https://badge.buwryy.net/vkintox/release.svg?mode=light">
    </picture>
  </a>
  <a href="https://git.buwryy.net/VKIntox/VKIntox/src/branch/main/LICENSE">
    <picture>
      <source media="(prefers-color-scheme: dark)"
              srcset="https://shieldcn.dev/badge/license-GPL--3.0%20%7C%20Zlib.svg?variant=secondary&size=sm&mode=dark&logo=lu:scale">
      <img alt="License: GPL-3.0 | Zlib"
           src="https://shieldcn.dev/badge/license-GPL--3.0%20%7C%20Zlib.svg?variant=secondary&size=sm&mode=light&logo=lu:scale&nocache=1">
    </picture>
  </a>
  <a href="https://github.com/VKIntox/VKIntox/stargazers">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/stars/VKIntox/VKIntox.svg?variant=secondary&size=sm&mode=dark">
      <img alt="GitHub Stars" src="https://shieldcn.dev/github/stars/VKIntox/VKIntox.svg?variant=secondary&size=sm&mode=light">
    </picture>
  </a>
  <a href="https://github.com/VKIntox/VKIntox/network">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/github/forks/VKIntox/VKIntox.svg?variant=secondary&size=sm&mode=dark">
      <img alt="GitHub Forks" src="https://shieldcn.dev/github/forks/VKIntox/VKIntox.svg?variant=secondary&size=sm&mode=light">
    </picture>
  </a>
  <a href="https://discord.gg/HrUrzXAxPV">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://shieldcn.dev/discord/members/HrUrzXAxPV.svg?variant=secondary&size=sm&mode=dark">
      <img alt="Discord Members" src="https://shieldcn.dev/discord/members/HrUrzXAxPV.svg?variant=secondary&size=sm&mode=light">
    </picture>
  </a>
  <a href="https://github.com/VKIntox/VKIntox/actions/workflows/ci.yml">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="https://badge.buwryy.net/vkintox/ci.svg?mode=dark">
      <img alt="CI" src="https://badge.buwryy.net/vkintox/ci.svg?mode=light">
    </picture>
  </a>
</p>


<p align="center">
  <img src="assets/showcase_screenshot1.png" width="100%" alt="VKIntox running on Roblox via Sober.">
</p>
<p align="center">
  <img src="assets/showcase_screenshot2.png" width="49%" alt="The About menu.">
  <img src="assets/showcase_screenshot3.png" width="49%" alt="The Settings menu, showcasing depth resolve settings.">
</p>

VKIntox is a Vulkan PostFX layer with ReShade `.fx` shader support, that has developed proper depth resolving.

## Install

```sh
curl -fsSL https://vkintox.buwryy.net/setup | bash
```

uninstall:

```bash
curl -fsSL https://vkintox.buwryy.net/setup | bash -s -- uninstall
```

### Roséline with x86-64 Rosemary on Fedora ARM64

With native Roséline and a Rosemary runner already set up to run via muvm/FEX, install the x86-64 Vulkan layer into your user account:

```bash
bash scripts/setup --roseline --latest --yes
```

The installer configures Roséline's runner environment with the layer's Vulkan manifest path. It also switches Roblox's graphics mode from Automatic to Manual (level 7), because Automatic keeps changing the render resolution and makes effects resize and blink. A manual level you already chose is kept, and uninstalling restores Automatic if the level is still the one setup picked. Launch Roblox once and close it before running setup, so its settings file exists. The Roséline Flatpak requires a native ARM64 Rosemary runner on ARM64.

### Or, build manually:

```bash
git clone https://git.buwryy.net/VKIntox/VKIntox.git
cd VKIntox
./setup # ... shows usage
```

enable with `ENABLE_VKINTOX=1 /path/to/game-executable`.

VKIntox builds on x86_64 and aarch64. On x86_64, `scripts/arm64-smoke.sh` runs an aarch64 build through vkcube in an Arch Linux ARM container using podman and qemu-user.

## Why VKIntox over vkBasalt?

- VKIntox supports **depth effects**, fully. This means you can get effects like **SSR** and **ambient occlusion**... on Linux! The depth resolving uses an advanced, very likely functioning approach.
- Pre-built releases, for **Arch, Fedora, openSUSE, Nix, Debian** and **Flatpak**!
- Easy install via one setup script
- Cool UI I guess?
- Advanced and proper stability

## Features

- A decent and evolved UI, inspired by Google's Material 3. Includes a theme editor, and background blur!
- Advanced depth resolving
- ReShade `.fx` support via conversion into Spir-V
- Shader manager
- Some built-in shaders, including MSAA and ExponentialFog
- Per-app profiles
- ReShade cross-compatible `.ini` profiles for saving shader settings
- Diagnostics, with frame, GPU usage and VRAM usage graphs. Shows 1% and 0.1% FPS lows
- Battletested X11 *and* Wayland support
- NVIDIA and Intel iGPU support, AMD untested.....
- A setup script with ease-of-use, for both local-compiled and remote installs
- Advanced backend stability, including but not limited to, wrapping every C resource in RAII, atomic config writes, registry lookups, and everything mostly running in async to make room for less freezes.
- Frame generation via MAKO

## Note:

- Flatpak installs assume your game is built with the 26.08 FreeDesktop SDK. If that's not the case, the game will ignore VKIntox and won't load it. For that, locally build maybe?
- Wine games are not widely tested, but are confirmed functioning well enough

## Star history

<p align="center">
  <a href="https://star-history.com/#VKIntox/VKIntox&Timeline">
    <img src="https://api.star-history.com/svg?repos=VKIntox/VKIntox&type=Timeline" alt="star history chart">
  </a>
</p>

## Credits

[vkShade](https://github.com/slobodaapl/vkShade) and [vkBasalt](https://github.com/DadSchoorse/vkBasalt) for the base of VKIntox, daaboulex for the Wayland overlay, crosire for the ReShade compilers, Dear ImGui for making the in-game overlay possible, and [MAKO](https://github.com/eugeniosegala/MAKO/) for the framegen foundation.

## License

All original VKIntox code/modifications are licensed under [**GPL-3.0-or-later**](LICENSE). Code inherited from [vkBasalt](https://github.com/DadSchoorse/vkBasalt), [vkBasalt_overlay](https://github.com/Boux/vkBasalt_overlay) and [vkDaedalus](https://github.com/Daaboulex/vkDaedalus) are licensed under [**the Zlib license**](LICENSE-zlib). Modified versions of inherited code fall under GPL-3.0-or-later. Submodules may have their own separate licenses and/or terms.

<p align="center">made with ♡ by <a href="https://git.buwryy.net/buwryy">buwryy</a>. join the <a href="https://discord.gg/HrUrzXAxPV">discord server!</a></p>
