# BlHttps

## Build

1. On Windows, install Visual Studio or Visual Studio Build Tools with **Desktop development with C++**, including the MSVC x86 tools and Windows SDK.
2. Run `.\build.bat` from the repository root.

The 32-bit DLL is written to `build\BlHttps.dll`. RedoBlHooks and TSFuncs are included in `external/`.

## Install

1. Close Blockland and any dedicated servers.
2. Install [RedBlocklandLoader](https://gitlab.com/Eagle517/redblocklandloader) if needed.
3. In the folder containing `Blockland.exe`, create `modules` if it doesn't exist.
4. Copy `build\BlHttps.dll` to `modules\BlHttps.dll`.
5. Start Blockland or the dedicated server.
