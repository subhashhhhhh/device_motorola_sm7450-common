# Common Device Tree for Motorola SM7450 (`sm7450-common`)

Common LineageOS 23.2 (Android 16) device tree for Motorola Snapdragon 7 Gen 1 (`SM7450` / `diwali`, `ro.board.platform=taro`) devices, tested on **Motorola Edge 50 (`tank`)**.

## Highlights
- Goodix UDFPS HIDL 2.3 wrapper with Motorola DRM LHBM ioctl (`0xc008649f`) and async `FodClientCallback`
- SELinux **Enforcing** vendor policy (`sepolicy/vendor`)
- `qca6750` Wi-Fi configuration, `moto-ims-ext` IMS support, QTI audio/media configuration
