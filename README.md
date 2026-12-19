<h1 align="center">CLI Chat</h1>

<p align="center">
  <strong>Terminal-native real-time messenger and instant edge file sharing.</strong>
</p>

<p align="center">
  Lightweight room chat, private whispers, background auto-sync, and high-speed broadcast file transfers.<br>
  Seamlessly connects native terminal CLI clients and web browser users on <a href="https://chat.cfat.site">chat.cfat.site</a> via Cloudflare edge relay.
</p>

<p align="center">
  <img alt="Version 2.1.0" src="https://img.shields.io/badge/version-2.1.0-5865F2">
  <img alt="C++17" src="https://img.shields.io/badge/C%2B%2B-17-00599C">
  <img alt="GUI Win32 C++" src="https://img.shields.io/badge/GUI-Win32%20C%2B%2B-00599C?logo=cplusplus&logoColor=white">
  <img alt="Windows x64" src="https://img.shields.io/badge/platform-Windows%20x64-0078D4">
  <img alt="Cloudflare Edge" src="https://img.shields.io/badge/relay-Cloudflare%20Edge-F38020?logo=cloudflare&logoColor=white">
</p>

<p align="center">
  <a href="https://github.com/shifatsrm09/CLI-chat/releases/latest/download/glu.exe" aria-label="Download CLI Chat GLU for Windows">
    <img src="resources/download-button.svg" alt="Download glu.exe" width="310" height="49">
  </a>
</p>

<p align="center">
  <a href="https://github.com/shifatsrm09/CLI-chat/releases/latest">All Releases &amp; Binaries</a>
  · <a href="#features">Features</a>
  · <a href="#quick-start">Quick Start</a>
  · <a href="#glu--tray-mode">GLU &amp; Tray</a>
  · <a href="#commands">Commands</a>
</p>

<br>

## Features

- **Cross-Platform Interop:** Chat between command-line terminals and web browsers on [chat.cfat.site](https://chat.cfat.site) with zero configuration.
- **High-Speed File Sharing (`/send`):** 16 KB chunked streaming, Deflate compression, and automatic packet drop recovery (`file_request_chunks`). Broadcasts to all room participants simultaneously.
- **Target File Auto-Sync (`/target`):** Watches a local file for changes and auto-transmits the update to the room whenever you save in your editor.
- **Close-to-Tray Native Host (`glu.exe`):** Native Windows C++ host that intercepts the window close button (`X` or Alt+F4) and minimizes to the System Tray, keeping transfers active in the background.
- **Private Whispers (`/w`):** Direct 1-to-1 targeted messaging within any room.
- **Connectivity:** GLU connects to the CFAT WebSocket relay and reconnects automatically after network interruptions.

---

## Quick Start

Run `glu.exe` on Windows. Enter your PIN, username and room code. Press Enter at the room prompt to use 6767.

### Build from source

Install CMake 3.24+, Ninja and MinGW-w64 with GCC, G++ and windres on PATH. The first build downloads pinned copies of nlohmann/json and miniz. Exit GLU from the tray before replacing a running executable.

```powershell
./build
.\build\glu.exe --user alice --room 6767
```

Only `build/glu.exe` is needed to run GLU. Use `--ws-url` to select another compatible relay.

## GLU & Tray Mode

`glu.exe` runs the chat engine and Win32 interface in one process.

- **Close to Tray:** Clicking the **X** button hides the console window into the Windows System Tray while keeping WebSocket connections and file transfers alive.
- **Restore:** Double-click the tray icon to restore the terminal window instantly.
- **Tray Menu:** Right-click the tray icon for **Show Terminal**, **Hide to Tray**, and **Exit glu**.

---

## Commands

| Command | Description |
|:---|:---|
| `/help` | Show available commands |
| `/list` | List online users in the room |
| `/room [name]` | Display active room or switch to a new room |
| `/send <path>` | Send a file to everyone in the room |
| `/target <path>` | Watch a file and auto-send whenever saved |
| `/target off` | Stop watching the target file |
| `/w <user> <msg>` | Send a private whisper message |
| `/ls` | List files in current directory |
| `/dir` | Print current working directory |
| `/quit` | Disconnect and exit |

---

## Currently Supported Platforms

| Platform | Executable | Status |
|:---|:---|:---|
| Windows x64 (GLU + Tray) | `glu.exe` | ✅ Available |
| Web Browser | [chat.cfat.site](https://chat.cfat.site) | ✅ Live |
