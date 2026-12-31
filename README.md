# UniXNU · iPadOS for OnePlus Pad 2 Pro

基于 [UniXNU](https://github.com/UniXNU/UniXNU) 的开源移植项目，目标是让 iPadOS 在一加平板 2 Pro 上原生运行，并保留 ColorOS 作为默认启动系统。

> [!IMPORTANT]
> 项目处于实验阶段，仅发布源码。仓库不提供可直接刷入的系统镜像或一键安装包。调整分区可能清空设备数据。其他机型或容量版本请勿套用此布局。

## 支持范围

| 项目 | 当前状态 |
| --- | --- |
| 设备 | 一加平板 2 Pro（OPD2413，代号 `erhai`），已测试 16 GB + 512 GB 版本 |
| 系统 | iPadOS 27.0.1（24A446），4 KiB 内存页 |
| 双系统 | ColorOS 默认启动，iPadOS 使用独立存储分区，通过电脑临时引导 |
| 显示与输入 | 图形加速、触控、亮度调节和锁屏唤醒已接入 |
| 音频 | 已验证扬声器外放和音量调节 |
| Wi-Fi | 已验证热点扫描，真实网络连接和上网仍待验证 |
| 其他功能 | 蓝牙、充电管理、深度睡眠及 AirDrop 尚未完成整机验证 |

本项目暂未提供脱离电脑的双系统选择菜单。长期稳定性和原厂系统更新兼容性仍在验证中。

## 本地检查

使用 Python 3.11 或更高版本，并安装 Git 和设备树编译器（`dtc`）。以下命令在电脑上运行，无需连接平板。

```sh
git clone https://github.com/FengCi0/UniXNU-erhai-ipados.git
cd UniXNU-erhai-ipados
python3 scripts/prepare-root-policies.py
python3 scripts/check-erhai.py
python3 package/tests/test_erhai_dual.py -v
```

首次检查会从固定版本的 [UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng) 获取公开的验证文件并核对 SHA-256。完整构建另需 macOS、Xcode、UniXNU 构建环境，以及自行准备的系统和设备固件。

## 参与项目

设备参数见 [board.toml](board.toml)，上游依赖见 [feeds.toml](feeds.toml)。欢迎在 [Issues](https://github.com/FengCi0/UniXNU-erhai-ipados/issues) 中提供机型、系统版本、复现步骤和脱敏后的错误信息。请勿上传设备标识、网络凭据、个人文件或固件。

## 许可与致谢

项目采用 [BSD-2-Clause-Patent](LICENSE) 许可证。第三方代码遵循各自的许可条款，来源见 [NOTICE](NOTICE)。感谢 UniXNU、[OnePlus Pad 2 Pro macOS](https://github.com/yzddmr6/onepluspad-2pro-macos) 和 [NativeMetal-A830](https://github.com/deanu/NativeMetal-A830) 等上游项目的贡献。

本项目由社区独立开发，与 Apple 或一加无官方关联。
