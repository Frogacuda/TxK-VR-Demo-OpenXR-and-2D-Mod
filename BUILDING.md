# Building from source

Use 64-bit Windows, Visual Studio with the Desktop development with C++ workload and Windows SDK, CMake 3.21 or later, and Python 3. Python is used during the build to generate the local-install patches.

Run these commands in PowerShell from the repository root. CMake's default generator should be a Visual Studio generator. Use `-G` with your installed Visual Studio generator if needed.

```powershell
git submodule update --init
cmake -S . -B build-win32 -A Win32
cmake --build build-win32 --config Release --target txk_game_capture

$demo = 'D:/Games/TxK VR Demo'
$bridge = (Resolve-Path 'build-win32/Release/txk_game_capture.dll').Path
cmake -S . -B build-x64 -A x64 "-DTXK_LAUNCHER_DEMO_DIR=$demo" "-DTXK_LAUNCHER_BRIDGE=$bridge"
cmake --build build-x64 --config Release --target txk_launcher
```

The original demo directory is read during patch generation. The build checks the executable's SHA-256 digest before generating the Windows launcher's embedded patch data. Players supply their own original demo directory at setup.

Build the Windows ZIP from a completed Release build using the allowlisted packaging script.

```powershell
.\release\Package-Windows.ps1 -LauncherExe .\build-x64\Release\TxKLauncher.exe -OutputDirectory .\out -Version 0.1.0-preview.1
```

The ZIP contains the launcher, the approved halo, the player README, and notices. The OpenXR dependency is pinned as a Git submodule to the revision used by the launcher build.
