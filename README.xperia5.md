# Xperia 5 ARM64 Linux kernel

This tree contains the complete Linux 6.18.64 source and the Sony Xperia 5 Bahamut port. The device changes derive from the SOV41 #796 baseline. The release removes unused Iris and ET580 diagnostics and keeps the SMMU code used by Iris, and replaces local build paths with reproducible inputs. The exact device validation applies to #796; see the main repository for the hardware tests and limitations.

Build with an AArch64 cross compiler. The generated DTB must exist before assembling the kernel's built-in DTB. To include the Xperia 5 initramfs, first build the archive as described in the main repository, set CONFIG_INITRAMFS_SOURCE, then run olddefconfig.

```sh
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
make O=out xperia5_defconfig
make O=out qcom/sm8150-sony-xperia-kumano-bahamut.dtb
make O=out -j14 Image modules
```

See [the main Xperia 5 Linux repository](https://github.com/Dn3u/Xperia_5-Linux) for device configuration, the initramfs, userspace package recipes and firmware requirements.

Linux retains its [original licensing terms](COPYING), including applicable per-file licenses and the Linux syscall exception.
