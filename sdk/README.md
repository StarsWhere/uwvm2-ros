# WROS SDK v2

Install the guest SDK from [UlteSoft/uwvm2-ros-sdk-v2](https://github.com/UlteSoft/uwvm2-ros-sdk-v2).

This repository contains the **uwvm2-ros virtual machine**. Language bindings,
platform SDKs, examples, development manuals, precompiled toolchains and Wasm
language runtimes are maintained in the separate SDK repository.

Run the SDK installer's `plan` and `install` commands at the same revision.
Set `UWVM_ROS_SDK_ROOT` to the installation directory reported by the installer.
Running a guest requires uwvm2-ros and its configured WASI/ROSv2 permissions.

当前仓库维护虚拟机。SDK v2 的安装器按固定版本准备开发工具、头文件和示例。
安装方法和已验证的语言、平台组合见 [SDK v2 中文说明](https://github.com/UlteSoft/uwvm2-ros-sdk-v2/blob/main/README.zh.md)。
