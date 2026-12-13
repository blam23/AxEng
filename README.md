# AxEng

A Windows and Web game engine, built using Dawn (WebGPU), C++, and Lua.

Currently being used to create \<Untitled Factory Simulation Game>
<img width="1627" height="1020" alt="image" src="https://github.com/user-attachments/assets/e7847de9-7a09-4ca7-9174-d6d2ae599cac" />

And \<Untitled Survivor-like> (this will be open sourced at some point)
<img width="1919" height="1079" alt="image" src="https://github.com/user-attachments/assets/c7a3d8b3-d1e7-4f34-ac55-110a317ade57" />

And \<Untitled Voxel Game>
<img width="1726" height="978" alt="Sunset through the trees" src="docs/images/untitled_voxel_game_sunset.png" />
<img width="1518" height="903" alt="A storm over the water" src="docs/images/untitled_voxel_game_storm.png" />


## Building on Windows

Install xmake, LLVM Clang, Visual Studio C++ build tools, and a Windows SDK.
Set `VCPKG_ROOT` to your vcpkg checkout. Normal builds use the existing
`build/vcpkg_installed` dependencies without running vcpkg's manifest and ABI checks.
To install or validate dependencies, enable the full check when configuring:

```powershell
xmake f -y -p windows -a x64 -m debug --toolchain=clang --vcpkg_full_check=y
xmake -y
xmake run Tests
```

The full check can be skipped again with `--vcpkg_full_check=n`. The [build.ps1](build.ps1)
wrapper also uses the quick path by default; pass `-FullVcpkgCheck` to run the manifest check.

## Compiling and running applications
The AxEng CLI has a few important switches.

    --in    Path to the project to run or compile

    --out   Path to compile to

    -c      Compile the given project

    --source
            Write Lua scripts and the manifest as source text instead of LuaJIT bytecode.

    -x      Clean the out directory before doing anything (WARNING: WILL CLEAN THE ENTIRE OUT DIRECTORY!)

    -r      Run the project
              Can be used with compilation, in which case it will run the compiled application from the output folder.

    -q      Recompile the compiler before compiling!
              The compiler is just another application, if you've made changes to it you need to recompile it with this option.

    -v      Verbose mode, enables all printing levels

    --allow-io
    --allow-os
    --allow-threads

            Allows the application to use the built-in lua io and os libraries.
            The allow-threads option runs a background thread to delegate tasks.
            The compiler requires --allow-io and --allow-os, this includes when compiling projects that don't need those permissions.
            The editor requires all three.

Editor specific options:

    --project     The project to open
    --compile_to  Where the project will get compiled to and run from

## Generating a VS2026 solution

To generate a sln file to open with VS:

    xmake project -k vsxmake --lsp=clangd

This is useful for if you want to use Visual Studio for debugging.

## Example VSCode Launch JSON

The following will compile and launch the editor, and make it load the tower_mancer demo project:
```json
{
    "name": "AxEdit",
    "type": "cppvsdbg",
    "request": "launch",
    "program": "${workspaceFolder}\\build\\windows\\x64\\release\\AxEng.exe",
    "args": [
    "-cxrvq",
    "--in",
    "${workspaceFolder}\\editor",
    "--out",
    "${workspaceFolder}\\AxEdit",
    "--allow-threads",
    "--allow-io",
    "--allow-os",
    "--project",
    "${workspaceFolder}\\tower_mancer",
    "--compile_to",
    "${workspaceFolder}\\TowerMancer"
    ],
    "cwd": "${workspaceFolder}",
    "console": "integratedTerminal",
    "preLaunchTask": "xmake: build release"
}
```

<img width="1922" height="1112" alt="image" src="https://github.com/user-attachments/assets/232e0a44-ee8a-442f-b99a-a3c72c7c5c1a" />
