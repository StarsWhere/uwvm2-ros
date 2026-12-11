/*************************************************************
 * UlteSoft WebAssembly Virtual Machine (Version 2)          *
 * Copyright (c) 2025-present UlteSoft. All rights reserved. *
 * Licensed under the APL-2.0 License (see LICENSE file).    *
 *************************************************************/

/**
 * @author      MacroModel
 * @version     2.0.0
 * @copyright   APL-2.0 License
 */

/****************************************
 *  _   _ __        ____     __ __  __  *
 * | | | |\ \      / /\ \   / /|  \/  | *
 * | | | | \ \ /\ / /  \ \ / / | |\/| | *
 * | |_| |  \ V  V /    \ V /  | |  | | *
 *  \___/    \_/\_/      \_/   |_|  |_| *
 *                                      *
 ****************************************/

module;
#include <uwvm2/utils/container/standard.h>
#include <uwvm2/utils/allocator/resource_limit.h>
#include <uwvm2/runtime/checkpoint/host_memory_phase.h>

// std
#include <cstddef>
#if defined(UWVM_ROS_ZERO_HOST_DEFAULTS)
# include <cstdlib>
# include <vector>
# include <new>
# include <stdexcept>
#endif
#include <cstdint>
#include <climits>
#include <cstring>
#include <limits>
#include <concepts>
#include <bit>
#include <memory>
#include <utility>
// macro
#include <uwvm2/uwvm_predefine/utils/ansies/uwvm_color_push_macro.h>
#include <uwvm2/utils/macro/push_macros.h>
#include <uwvm2/imported/wasi/wasip1/feature/feature_push_macro.h>
// platform
#if (!defined(__NEWLIB__) || defined(__CYGWIN__)) && !defined(_WIN32) && __has_include(<dirent.h>) && !defined(_PICOLIBC__)
# include <unistd.h>
#endif
#if defined(UWVM_ROS_ZERO_HOST_DEFAULTS) && defined(__linux__)
# include <sys/vfs.h>
# include <sys/epoll.h>
# include <poll.h>
# include <sys/socket.h>
# include <sys/uio.h>
# include <netinet/in.h>
# include <fcntl.h>
# include <unistd.h>
#endif
#if !defined(_WIN32)
# include <errno.h>
#endif

export module uwvm2.imported.wasi.wasip1.func:base;

import fast_io;
import uwvm2.uwvm_predefine.utils.ansies;
import uwvm2.uwvm_predefine.io;
import uwvm2.utils.container;
import uwvm2.utils.utf;
import uwvm2.object.memory.linear;
import uwvm2.imported.wasi.wasip1.abi;
import uwvm2.imported.wasi.wasip1.fd_manager;
import uwvm2.imported.wasi.wasip1.memory;
import uwvm2.imported.wasi.wasip1.environment;
import :posix;
import :checkpoint_io;

#ifndef UWVM_MODULE
# define UWVM_MODULE
#endif
#ifndef UWVM_MODULE_EXPORT
# define UWVM_MODULE_EXPORT export
#endif

#include "base.h"

