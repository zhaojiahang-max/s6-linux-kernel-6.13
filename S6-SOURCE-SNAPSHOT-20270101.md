# S6 H130 #246c source snapshot — 2027-01-01

This is the cumulative Linux 6.13.7 source used for the S6 H130 #246c multimedia work, including the earlier camera, OTG, thermal, memory, QSEE and KernelSU integration. The canonical local tree was `s6-h130-media-246/source`; no working development repository was overwritten to prepare this publication.

## Required embedded device tree preparation

The existing ARM64 assembly includes `arch/arm64/kernel/s6_builtin.dtb`. The old tracked binary has been removed so that a stale embedded tree cannot silently accompany the new source. `arch/arm64/kernel/s6_builtin.dts` is a textual decompilation of the exact #246c embedded tree and preserves its numeric phandles. This snapshot is separate from the normal board DTS because the historical integration embeds a prepared tree.

Install `device-tree-compiler`, then run **before every clean source build**:

```sh
./scripts/s6-prepare-builtin-dtb.sh
mkdir -p ../build-246c
cp arch/arm64/configs/sm7150-h130-246c.config ../build-246c/.config
make O=../build-246c ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION=+ olddefconfig
make O=../build-246c ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LOCALVERSION=+ KBUILD_BUILD_VERSION=246 KBUILD_BUILD_TIMESTAMP='Thu Dec 31 22:00:00 CST 2026' KSU_GIT_VERSION_VALID=1 KSU_GIT_VERSION=2767 -j"$(nproc)" Image.gz modules
```

The complete archived build configuration is `arch/arm64/configs/sm7150-h130-246c.config`; the existing board defconfig remains unchanged from the tested source. Set your compiler and build environment to match the original environment for binary reproducibility. This synchronization validates the textual device tree by recompiling it and comparing all normalized nodes and properties with the original embedded DTB. It does **not** rerun a full kernel build or claim a new device test.

## Companion source and external modules

The companion `s6-mainline-613` repository contains Android/partition integration sources, build/packaging scripts, the #239-r1 external FastRPC module, the DBMD4 bounded self-test module, and the local “星辰” wake application. The r1 FastRPC module was deliberately built separately; this publication does not silently substitute it for the in-tree `drivers/misc/fastrpc.c`. DBMD4 self-tests are not a completed low-power wake driver.

All source changes are preserved; build objects, boot images, firmware downloads, private credentials and signing keys are not part of this source snapshot. Generated embedded DTB files remain local build products.

## Gitee restoration

Combine the five `s6-linux-*` repositories by their original relative paths, omitting each shard's top-level `README.md` and `RESTORE-INDEX.md`. Use the current per-shard index: some driver directories have historically lived in `s6-linux-core`, so do not assume that every driver belongs to `s6-linux-drivers-main`. The publication verifies that the merged source tree, file modes and symlinks equal this complete kernel tree.
