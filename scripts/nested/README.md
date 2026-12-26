<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Nested test harness

These scripts start an isolated Phosphor instance in test mode, capture and record output frames, and dump compositor
state through `phosphorctl`.

## Contents

| File | Purpose |
| --- | --- |
| `run-nested.sh` | Starts Phosphor inside a private D-Bus session and writes `env.sh` |
| `capture.sh` | Captures one output framebuffer to a PNG file through `test.capture` |
| `record.sh` | Records one output for some seconds through `test.recordStart` and `test.recordStop`, as H.264 with `ffmpeg` or as a raw `.rgba` stream |
| `dump-windows.sh` | Prints outputs, views, surfaces, and stats through `test.dump` |

## Use

1. Build Phosphor with `cmake --workflow --preset dev`.
2. Start a headless test session with one output:

   ```sh
   ./scripts/nested/run-nested.sh --output 1280x720
   ```

3. To open visible host Wayland windows instead of headless outputs, set `PHOSPHOR_NESTED_VISIBLE=1` before running `run-nested.sh`.
4. Source the printed `env.sh` file in another terminal.
5. Run `./scripts/nested/dump-windows.sh`, `./scripts/nested/capture.sh /tmp/out.png` or
   `./scripts/nested/record.sh /tmp/out.mp4 10`.

`run-nested.sh` passes unknown options to Phosphor. In test mode, a screen reader on the private session bus cannot
read Phosphor by default, and Phosphor shows no notifications there. To turn both on, add `--session-bus`:

```sh
./scripts/nested/run-nested.sh --output 1920x1080 --session-bus
```

## Environment

| Variable | Default | Use |
| --- | --- | --- |
| `PHOSPHOR_BUILD_DIR` | `build` in the repository | The build tree. The scripts run the binaries in its `bin` folder |
| `PHOSPHOR_BIN` | `$PHOSPHOR_BUILD_DIR/bin/phosphor` | The compositor that `run-nested.sh` starts |
| `PHOSPHORCTL_BIN` | `$PHOSPHOR_BUILD_DIR/bin/phosphorctl` | The IPC client of every script |
| `PHOSPHOR_SOCKET` | Set by `env.sh` | The IPC socket of the instance |
| `PHOSPHOR_NESTED_VISIBLE` | Not set | `1` opens host Wayland windows instead of headless outputs |
| `PHOSPHOR_SESSION_DIR` | A new `/tmp/phosphor-nested-XXXXXX` | The session folder of `run-nested.sh`, which holds `env.sh` and the logs |
| `PHOSPHOR_NO_DBUS_SESSION` | Not set | `1` starts Phosphor without a private D-Bus session. Phosphor then refuses `--session-bus` |
