# S6 H130 #247 source snapshot — 2027-01-02

This master preserves the complete Linux 6.13.7 #247 tree from `s6-h130-susfs-247/source`, including SUSFS v2.4.0 (upstream `6f9e0f806636b2fcf871426791ef820a49d52192`) and KernelSU integration. The #247 boot was previously validated with LOS 23.2; this publication does not claim a new build or runtime test.

The complete tested configuration is `arch/arm64/configs/sm7150-h130-247.config`. Prepare the embedded device tree using `./scripts/s6-prepare-builtin-dtb.sh`, copy the configuration into a separate build output directory, run olddefconfig, and build with ARCH=arm64, CROSS_COMPILE=aarch64-linux-gnu-, LOCALVERSION=+, KBUILD_BUILD_VERSION=247, KBUILD_BUILD_TIMESTAMP='Fri Jan 01 07:26:43 UTC 2027', KSU_GIT_VERSION_VALID=1 and KSU_GIT_VERSION=2767. See the companion project source snapshot for the exact build/pack scripts, external modules, boot integration and experimental #248/ACK 7.3 sources.

The old #246c configuration and snapshot guide remain as historical material. Generated DTBs and binaries are not added. The #247 embedded DTB is checked to be identical to #246c, so its existing textual source remains valid. The five Gitee shards merge exactly to this complete GitHub kernel tree, preserving paths, modes and symbolic links; omit each shard's top-level README.md and RESTORE-INDEX.md.
