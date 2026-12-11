# fast_io in uwvm2-ros

The imported `include/`, `share/`, `.clang-format` and `license.txt` come from the local `fast_io_new` checkout at `272584029863421c3c4721013485e6aa5a4b8304`. The upstream license is MIT. The upstream Git tree IDs are `287fa48f908dc6c7ab426656765845fb5a1e1532` for the headers and `cb6a2823edd7dd590da77aafb0fab81e49841287` for the module sources.

The 942 upstream files were verified against that commit. The SHA-256 of their manifest is `7425bd369489fcf41e4e775c9700969754645aad9332b99e7636e45008f6e898`. The manifest uses UTF-8 lines of the form `<lowercase file SHA-256><two spaces><relative path><LF>`, sorted by relative path.

This distribution carries forward the VM's file-loader bounds checks, filesystem adapters, syscall and thread behavior and C++ module exports. Upstream's scoped ownership handles mapping failures in the Windows shared-memory code. The crypto module's existing CRC32C feature query follows the hardware paths compiled by this snapshot. The generic ROS C++ adapter uses the public freestanding async task interface.
