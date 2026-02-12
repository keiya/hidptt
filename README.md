# hidptt

Send real HID keyboard events (F12) via Karabiner-VirtualHIDDevice on macOS, controlled by Stream Deck or any TCP client.

## Problem

[Typeless](https://typeless.ch/) (AI Speech-to-Text app) lets you assign a hotkey to toggle dictation. However, it only recognizes key events from **physical HID keyboards** — virtual/synthetic key events are silently ignored.

This means:

- **Elgato Stream Deck** hotkeys don't work (Stream Deck uses CGEvent-level key simulation)
- **CGEventPost** doesn't work (application-level virtual events)
- **IOHIDUserDevice** doesn't work without Apple Developer entitlements (AMFI kills the process on macOS Sequoia)

## Architecture

```
Stream Deck button
  ↓ (WebSocket, managed by SD app)
SD Plugin (Node.js, user-space)
  ↓ (TCP localhost:49820)
hidptt daemon (root, C)
  ↓ (Unix socket, Karabiner protocol)
Karabiner-VirtualHIDDevice-Daemon
  ↓ (DriverKit)
macOS HID subsystem → Typeless sees F12
```

The `hidptt` daemon runs as root (required for Karabiner socket access) and listens on `127.0.0.1:49820` for TCP commands. The Stream Deck plugin connects on button press/release and sends `down`/`up` commands.

## Requirements

- macOS 13+ (tested on macOS 15 Sequoia)
- [Karabiner-Elements](https://karabiner-elements.pqrs.org/) installed and running
- `sudo` (the daemon socket is root-only)
- [Elgato Stream Deck](https://www.elgato.com/stream-deck) (for the SD plugin)
- Node.js 20+ (for building the SD plugin)

## Build

```bash
# Build the daemon
clang -o hidptt hidptt.c

# Build the Stream Deck plugin
cd sdplugin && npm install && npm run build
```

## Usage

### 1. Start the daemon

```bash
sudo ./hidptt
```

The daemon connects to Karabiner, initializes a virtual keyboard, and listens on `127.0.0.1:49820`. You should see:

```
Daemon socket: /Library/Application Support/org.pqrs/tmp/rootonly/vhidd_server/xxxxx.sock
Virtual keyboard ready.
Listening on 127.0.0.1:49820
```

### 2. Install the Stream Deck plugin

```bash
# Link the plugin for development
cd sdplugin
streamdeck link com.keiya.hidptt.sdPlugin

# Or copy manually for production
cp -r sdplugin/com.keiya.hidptt.sdPlugin \
  ~/Library/Application\ Support/com.elgato.StreamDeck/Plugins/
```

Then add the "HID PTT" action to a Stream Deck button.

### 3. Manual testing (without Stream Deck)

```bash
# F12 key down
echo "down" | nc localhost 49820

# F12 key up
echo "up" | nc localhost 49820
```

## TCP Protocol

The daemon accepts TCP connections on `127.0.0.1:49820` with line-delimited commands:

| Command  | Effect                    |
|----------|---------------------------|
| `down\n` | Send F12 key down report  |
| `up\n`   | Send F12 key up report    |

Multiple clients can connect simultaneously. Connections are short-lived (connect, send command, close).

## How it works

1. Finds the Karabiner VirtualHIDDevice daemon's Unix socket (`/Library/Application Support/org.pqrs/tmp/rootonly/vhidd_server/*.sock`)
2. Sends a `virtual_hid_keyboard_initialize` request via the `pqrs::local_datagram` protocol
3. Waits for `virtual_hid_keyboard_ready` response from the daemon
4. Listens on TCP `127.0.0.1:49820` for `down`/`up` commands
5. Translates commands to HID keyboard input reports with F12 (HID usage `0x45`)
6. Sends reports via the Karabiner Unix socket → DriverKit → macOS HID subsystem

## Why not just use CGEvent / AppleScript?

Some apps (including Typeless) monitor keyboard input at the IOKit HID level, not the CGEvent level. They only see events from devices registered in the HID subsystem. Karabiner's DriverKit extension creates a proper virtual HID device that appears as real hardware to these apps.
