# lsfg-vk
This project brings [Lossless Scaling's Frame Generation](https://store.steampowered.com/app/993090/Lossless_Scaling/) to Linux!

### Cyberpunk 2077 on two RTX 3090s with NVLink

In a 4K ray tracing run with DLSS preset K, LSFG 3× and flow scale 1.0, the game
averaged **34.2 real FPS on one GPU and 37.4 on two**. At the full multiplier,
that corresponds to **102.6 and 112.2 estimated total FPS**, respectively.

[See all five benchmarks, including measured real FPS and estimated generated and total FPS](https://github.com/gilvbp/lsfg-vk/blob/feat/hud/docs/NVLink-Guide.md#cyberpunk-2077).
Each mode ran once without warmup. The NVLink implementation is on [`feat/hud`](https://github.com/gilvbp/lsfg-vk/tree/feat/hud).

### Installation

>[!CAUTION]
> **This is a work-in-progress**. While frame generation has worked in quite a few games, compatibility in many games as well as frame pacing issues still need to be fixed.

You can install lsfg-vk by running this in your command line:
```bash
curl -sSf https://pancake.gay/lsfg-vk.sh | sh
```
<sup>Note: This script is extremely primitive and will not work on all distros. It has been written for Arch Linux and its derivations</sup>

Please see the [Wiki](https://github.com/PancakeTAS/lsfg-vk/wiki) for more information and join the [Discord](https://discord.gg/losslessscaling) for help (In order to see the linux channels, verify your Steam account.)

>[!WARNING]
> Please do not open GitHub issues for anything other than feature requests. Due to the nature of this project, it is much easier to deal with issues through Discord, than GitHub. Use the #linux-reports channel for game compatibility.
