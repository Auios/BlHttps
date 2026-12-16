# BlHttps

BlHttps is a [RedBlocklandLoader](https://gitlab.com/Eagle517/redblocklandloader) module that adds HTTP and HTTPS support to TorqueScript in Blockland.

It allows client and server add-ons to communicate with web APIs, send and receive data, and open web links in the default browser.

Requests run asynchronously using Windows' native WinHTTP library, with responses returned through TorqueScript callbacks.

## Build

Requires Windows and Visual Studio or Visual Studio Build Tools with the **Desktop development with C++** workload installed.

All other dependencies are included in `external/`.

Run from the repository root:

```bat
build.bat
```

The compiled 32-bit DLL will be located at `build\BlHttps.dll`.

## Installation

1. Install [RedBlocklandLoader](https://gitlab.com/Eagle517/redblocklandloader).
2. Create a `modules` folder in your Blockland directory if it doesn't already exist.
3. Copy `BlHttps.dll` into the `modules` folder.
