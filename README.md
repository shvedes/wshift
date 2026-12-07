# wshift

**wshift** (**w**ayland **shift**) is a very small and lightweight night light filter
for the Hyprland compositor.
It utilizes `hyprland-ctm-control-v1` natively for smooth color switch aniamtion.
**wshift** is very similar to `hyprsunset` in functionality, but was intentionally
built for [Vibranium](https://github.com/shvedes/vibranium) for tight integration with it. 
It still can be used as standalone tool.

## Table of contents

- [Usage](#usage)
- [Configuration](#configuration)
- [Requirements](#requirements)
- [Build](#build)
- [Install](#install)
- [JSON output](#json-output)
- [Control socket API](#control-socket-api)
  - [Profile requests](#profile-requests)
  - [CLI mapping](#cli-mapping)
  - [Events](#events)
- [Logs](#logs)
- [Notes](#notes)

## Usage

Use `wshift --help` for detailed information.

## Configuration

Configuration lives in `${XDG_CONFIG_HOME:-$HOME/.config}/wshift/config.json`:

```json
{
  "enabled": false,
  "temperature": 3000,
  "gamma": 100,
  "schedule": {
    "enabled": false,
    "profiles": [
      { "name": "day", "start": "07:00", "end": "19:00", "temperature": 6500, "gamma": 100 },
      { "name": "night", "start": "19:00", "end": "07:00", "temperature": 3000, "gamma": 100 }
    ]
  }
}
```

Invalid config keys and broken json syntax will be ignored.

## Requirements

- Hyprland with `hyprland-ctm-control-v1`
- Linux, a C++20 compiler, `libwayland-client`, `json-c`

## Build

```bash
make          # build/wshift
make check    # compile with -Werror
```

The default build links the GCC C++ runtime into the binary to reduce RAM use.
For a build with a shared C++ runtime, use `make -B SIZE_LDFLAGS=-Wl,--gc-sections`.

## Install

For the current user, run without sudo:

```bash
make install
systemctl --user daemon-reload
systemctl --user enable --now wshift
```

This installs the binary to `~/.local/bin/wshift` and the unit to
`~/.local/share/systemd/user/wshift.service`.

For a system-wide install, run the same command as root:

```bash
sudo make install
```

For an Arch package, run from the project root:

```bash
makepkg -si
```

## JSON output

Use `-j` or `--json`. Success goes to stdout.

```json
{"v":1,"ok":true,"data":{"enabled":true,"temperature":6500,"gamma":100,"daemon":true,"blocked":false,"outputs":1,"fading":false,"pid":1234,"min":1000,"max":20000,"step":100,"schedule":{"enabled":true,"profiles":[{"name":"day","start":"07:00","end":"19:00","temperature":6500,"gamma":100}],"active":"day"}},"format":"wshift/1"}
```

Errors go to stderr.

```json
{"v":1,"ok":false,"error":{"code":"blocked","message":"another CTM manager is active"},"format":"wshift/1"}
```

- `0` on success
- `1` for runtime errors
- `2` for invalid commands or arguments

## Control socket API

Other tools can talk to the daemon at `$XDG_RUNTIME_DIR/wshift.sock`.

- Use `AF_UNIX` and `SOCK_SEQPACKET`. Send one JSON object per packet.
- The socket has mode `0600` and accepts clients with the same UID.
- The daemon sends one reply and closes the connection, except for `subscribe`.
- The daemon allows 64 pending connections and waits up to 2 seconds for a request.
- Requests default to `"v": 1`. Replies use `"format": "wshift/1"`.

| Command | Fields | What it does |
| --- | --- | --- |
| `ping` | | Get the daemon version and PID |
| `status` | | Get the current state and profiles |
| `set` | `enabled`, `temperature`, `gamma` | Set all three values |
| `on` / `off` / `toggle` | | Change the enabled flag |
| `inc` / `dec` | Optional `step` (1–10000 K, default 100) | Adjust temperature |
| `gamma` | `gamma` | Set gamma |
| `schedule` | `enabled` (boolean) | Turn scheduling on or off |
| `profile` | `action` and any profile fields | List or edit profiles |
| `apply` | | Reapply the daemon's current settings |
| `reload` | | Read and apply `config.json` |
| `subscribe` | | Receive state updates |
| `quit` | | Reset the colors and stop the daemon |

The daemon saves setting changes to `config.json`. Temperature and gamma
changes update the active profile when one is in use.

```json
{"cmd":"set","enabled":true,"temperature":3500,"gamma":100}
```

### Profile requests

| Action | Fields |
| --- | --- |
| `list` | None. Returns the same schedule data as `status`. |
| `add` | `name`, `start`, `end`, `temperature`. Optional `gamma` defaults to 100. |
| `set` | `name` and any fields to change |
| `remove` | `name` |

Changes that would make profiles overlap return an error naming the conflict.

```json
{"cmd":"profile","action":"set","name":"day","end":"18:00"}
```

### CLI mapping

Most CLI commands have the same socket command. The CLI saves changes to
`config.json` and sends `reload`. This is also what `wshift apply` sends.
Use `wshift --help` for CLI aliases and flags.

### Events

Send `{"cmd":"subscribe"}` to keep the connection open. The first reply
contains `"data": {"subscribed": true}`. Updates have `"event": "state"` and
the same `data` as a `status` reply.

Updates cover setting changes, completed fades, schedule switches, and reloads.
The daemon accepts up to 64 subscribers and drops slow clients. Close the
connection to unsubscribe, or use `status` to check the state on demand.

## Logs

The daemon logs to `${XDG_CACHE_HOME:-$HOME/.cache}/wshift.log`. If both
variables are unset, it uses the runtime directory. CLI warnings go to stderr.

Run `wshift flush` to clear the log. The daemon keeps logging to the same file.
With `-j`, the result includes `path` and `flushed`.

## Notes

- Hyprland allows one CTM client at a time. If another client is active, wshift reports `blocked`.
- The daemon stops when Wayland disconnects. The systemd unit restarts it. Without systemd, run `wshift apply` to start it again.
- Use plain JSON in `config.json`. wshift rewrites it when settings change.
- MIT license. See [LICENSE](LICENSE).
