# TxK VR Demo - OpenXR and 2D Mod

![TxK title screen in desktop mode with a glowing vector tunnel behind the logo](docs/title-screen.png)

TxK Launcher modifies the 2015 TxK VR demo with broad headset support through OpenXR, native fullscreen monitor play, and unlocked campaign content. It also contains corrections to support variable framerates and resolutions. 

The TxK VR demo was originally exclusive to pre-release Oculus Rift dev kits. As the title was cancelled not long after due to IP disputes, and later developed into the heavily reworked Tempest 4000, this demo remains the only artifact of this version of the game. This Launcher aims to preserve
that artifact by making it accessible to more players in both its VR form and its intended 2D version. 

Extract the Windows x64 ZIP and open **TxKLauncher.exe**. Select **Locate TxK Demo…** and choose your installed or extracted January 16, 2015 demo folder containing `TxK-DK2.exe`. Select **VR** or **Monitor**, then choose **Play**. The launcher creates a separate patched copy from your files.

VR uses the active OpenXR runtime and its recommended per-eye resolution. The supersampling checkbox switches between 1× and 2× rendering. Monitor mode uses the desktop resolution. Both modes use the same save in the launcher's local game copy.

The hardware line shows the headset name reported by OpenXR. Use **Refresh** after connecting a headset or changing OpenXR runtimes. TxK reads the first XInput controller slot.

In VR, press **LB** to recenter your position and heading. **Start** pauses and resumes gameplay, and **Y** quits from the title screen.

When OpenXR puts the headset session on standby, TxK suspends gameplay and audio. Put the headset back on to continue the same run.

Gameplay defaults to 60 ticks per second in VR and Monitor mode. Rendering follows the display refresh rate.

## Direct launch

These commands skip the launcher window and use the supplied source for that run.

```text
TxKLauncher.exe --launch vr --source "D:\Games\TxK VR Demo" --ssaa on
TxKLauncher.exe --launch monitor --source "D:\Games\TxK VR Demo"
```

Add `--gameplay-hz 75` to either command to run gameplay at 75 ticks per second for that launch. Omit the flag or use `--gameplay-hz 60` for the default speed.

`--source` also accepts the path to the original `TxK-DK2.exe`. Omit it to use the folder selected in the launcher. Use `--ssaa off` for 1× in VR. The default data folder is `%LOCALAPPDATA%\TxK Mod`. Use `--data-dir "D:\TxK Mod"` for a separate profile. Direct launches return the game's exit code and write logs in the data folder.

The Windows ZIP includes the approved Tempest 4000 halo as `TxKLauncher.halo.dds`. Keep it beside the launcher for the packaged look. The launcher uses the original TxK halo when the sidecar is absent. To select a different local DDS, pass `--halo "D:\Textures\TheDot64.dds"`.

The original demo supplies the game assets and FMOD. The game needs [Microsoft's legacy DirectX runtime](https://www.microsoft.com/en-us/download/details.aspx?id=35). Install both the x64 and x86 [Microsoft Visual C++ runtimes](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist) if required. VR mode uses your installed headset runtime.

See the [third-party notices](THIRD-PARTY-NOTICES.md). The source repository includes build instructions in `BUILDING.md`.
