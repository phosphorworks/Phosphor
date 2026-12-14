<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Nested test harness

These scripts start an isolated Phosphor instance in test mode, capture output frames, and dump compositor state through `phosphorctl`.

## Contents

| File | Purpose |
| --- | --- |
| `run-nested.sh` | Starts Phosphor inside a private D-Bus session and writes `env.sh` |
| `capture.sh` | Captures one output framebuffer to a PNG file through `test.capture` |
| `dump-windows.sh` | Prints outputs, views, surfaces, and stats through `test.dump` |

## Use

1. Build Phosphor with `cmake --workflow --preset dev`.
2. Start a headless test session with one output:

   ```sh
   ./scripts/nested/run-nested.sh --output 1280x720
   ```

3. To open visible host Wayland windows instead of headless outputs, set `PHOSPHOR_NESTED_VISIBLE=1` before running `run-nested.sh`.
4. Source the printed `env.sh` file in another terminal.
5. Run `./scripts/nested/dump-windows.sh` or `./scripts/nested/capture.sh /tmp/out.png`.
