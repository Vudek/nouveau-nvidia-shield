# Nouveau driver for NVIDIA SHIELD Tablet (GK20A / Tegra124)

This repository contains the `drivers/gpu/drm/nouveau` driver subtree and
`include/uapi/drm/nouveau_drm.h` from Linux 7.2.0 with additional fixes and
optimizations for the NVIDIA Tegra K1 (GK20A) GPU on the NVIDIA SHIELD Tablet
(`wx_na_wf` / `tn8`).

The paths mirror the Linux kernel tree so the changes can be reviewed or
applied to a mainline kernel checkout at the corresponding locations.

## What is included

- Non-coherent GPU memory handling, buffer-object synchronization and
  dirty-range updates for GK20A.
- Fence, channel wait and event wakeup improvements.
- GEM/VM validation and legacy pushbuffer submission fixes.
- PMU, devfreq and clock fixes for the Tegra124 GK20A GPU.
- Backported Linux 7.3.1 fixes for HDMI SCDC handling, autosuspend teardown,
  RCU-free scheduling, BO pin error handling, pstate/reclock validation and
  UVMM UAF.
- UAPI additions used by the accompanying userspace driver changes.

## Integration

The tree is intended to be overlaid onto a Linux 7.2.0 source tree, for
example:

```sh
cp -a drivers include /path/to/linux-7.2/
```

Build the kernel module through the normal Linux kernel build for the
SHIELD Tablet configuration (`arch/arm/configs/shieldtablet_defconfig`).

## Repository notes

- License: `GPL-2.0-only` (see `COPYING` and the SPDX headers in the source
  files).
- Build outputs, module artifacts, local backups and editor files are ignored
  via `.gitignore`.
- The repository does not contain locally collected device dumps, firmware
  blobs, calibration data, private keys or credentials, network profiles,
  personal logs or telemetry.

## AI-assisted project

This is an AI-assisted project: the code changes and documentation were
developed with help from AI tools, reviewed and tested by the repository
owner (`Vudek`). AI assistance does not replace human review or hardware
validation.

<!-- Test of pull request access, please ignore. -->
