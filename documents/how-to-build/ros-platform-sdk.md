# Separate SDK and VM repositories

WROS SDK v2 provides
language bindings, robot platform SDKs, independent Xmake examples, precompiled
toolchains, Wasm language runtimes and bilingual development manuals.
This repository provides the uwvm2-ros virtual machine.

Use the installer to select a Linux ABI, language and platform at a fixed
revision. Set `UWVM_ROS_SDK_ROOT` to the directory in the installation receipt.
Copy the installed example into a project directory to build and run it.
[SDK v2 installation and first guest](https://github.com/UlteSoft/uwvm2-ros-sdk-v2)

A qualified example uses its own `xmake.lua` to build a Wasm program with the
precompiled SDK inputs. Building that program does not require an installed
uwvm2-ros. Running it requires the VM and the example's explicitly configured
WASI/ROS permissions and native resources. Consult the SDK's
[English qualification records](https://github.com/UlteSoft/uwvm2-ros-sdk-v2/blob/main/document/en/qualification.md)
or [Chinese SDK guide](https://github.com/UlteSoft/uwvm2-ros-sdk-v2/blob/main/README.zh.md)
for the actual qualified scope.

## Historical ROSv1 VM builds and vendor selection

The VM's ROS import and vendor selection options remain in this repository's
root `xmake.lua` and `xmake/ros_vendors.lua`. See the
[Linux build guide](linux.md) for explicit `import-u2rosv1-ros1`, `import-u2rosv1-ros2`,
`ros-vendor-*` and registry-header configuration.

Vendor selections require the coherent reviewed registry and matching native
provider built from the same interface definitions. These are explicit source
inputs; the VM does not silently select an SDK checkout or grant ROS authority.
The historical native Gateway uses the matching source from the
[archived SDK v1 repository](https://github.com/UlteSoft/uwvm2-ros-sdk).

## Regression tests

Maintained VM regression sources remain under `test`, including
`test/0073.ros-tests`. Test/tool output directories have local `.gitignore`
rules. SDK orchestration, private candidate deliveries and historical SDK
evidence moved to the SDK repository's ignored `.tmp` directory.
