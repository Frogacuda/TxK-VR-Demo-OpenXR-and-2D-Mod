# TxK Launcher

TxK Launcher adds OpenXR and native fullscreen monitor play to the January 2015 Windows build of Llamasoft’s TxK VR demo. The local patch restores progression through stage 100 and keeps gameplay on a 75 Hz clock while rendering follows the display.

Extract the Windows x64 ZIP and open **TxKLauncher.exe**. Select **Locate TxK Demo…** and choose your installed or extracted January 16, 2015 demo folder containing `TxK-DK2.exe`. Select **VR** or **Monitor**, then choose **Play**. The launcher creates a separate patched copy from your files.

VR uses the active OpenXR runtime and its recommended per-eye resolution. The supersampling checkbox switches between 1× and 2× rendering. Monitor mode uses the desktop resolution. Both modes use the same save in the launcher's local game copy.

The hardware line shows the headset name reported by OpenXR. Use **Refresh** after connecting a headset or changing OpenXR runtimes. TxK reads the first XInput controller slot.

In VR, press **LB** to recenter your position and heading. **Start** pauses and resumes gameplay, and **Y** quits from the title screen.

## Direct launch

These commands skip the launcher window and use the supplied source for that run.

```text
TxKLauncher.exe --launch vr --source "D:\Games\TxK VR Demo" --ssaa on
TxKLauncher.exe --launch monitor --source "D:\Games\TxK VR Demo"
```

`--source` also accepts the path to the original `TxK-DK2.exe`. Omit it to use the folder selected in the launcher. Use `--ssaa off` for 1× in VR. The default data folder is `%LOCALAPPDATA%\TxK Mod`. Use `--data-dir "D:\TxK Mod"` for a separate profile. Direct launches return the game's exit code and write logs in the data folder.

The Windows ZIP includes the approved Tempest 4000 halo as `TxKLauncher.halo.dds`. Keep it beside the launcher for the packaged look. The launcher uses the original TxK halo when the sidecar is absent. To select a different local DDS, pass `--halo "D:\Textures\TheDot64.dds"`.

The original demo supplies the game assets and FMOD. The game needs [Microsoft's legacy DirectX runtime](https://www.microsoft.com/en-us/download/details.aspx?id=35). Install both the x64 and x86 [Microsoft Visual C++ runtimes](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist) if required. VR mode uses your installed headset runtime.

See the [third-party notices](THIRD-PARTY-NOTICES.md). The source repository includes build instructions in `BUILDING.md`.
