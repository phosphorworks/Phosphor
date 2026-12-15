<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# vkms DRM writeback verification

This script runs Phosphor's live `vkms` atomic scanout and writeback capture test against a real Linux DRM kernel driver.

## Contents

| File | Purpose |
| --- | --- |
| `run-vkms-writeback.sh` | Finds a `vkms` DRM device (or boots a `virtme-ng` VM with `--vm`) and runs `test_phase8_drm` writeback pixel verification |

## Use

1. Build Phosphor with `cmake --workflow --preset dev`.
2. To test inside an isolated `virtme-ng` kernel VM, run:

   ```sh
   ./scripts/vkms/run-vkms-writeback.sh --vm
   ```

3. To test against an existing `vkms` DRM device on the host (loaded with `enable_writeback=1`), run:

   ```sh
   ./scripts/vkms/run-vkms-writeback.sh
   ```

Without `--vm`, if no `vkms` DRM device is accessible, the script exits with status `77`.
