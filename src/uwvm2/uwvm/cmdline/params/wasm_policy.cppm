module;
#include <cstddef>
#include <memory>
#include <uwvm2/utils/macro/push_macros.h>
#include <uwvm2/uwvm/utils/ansies/uwvm_color_push_macro.h>
export module uwvm2.uwvm.cmdline.params:wasm_policy;
import fast_io;
import uwvm2.utils.ansies;
import uwvm2.utils.cmdline;
import uwvm2.utils.container;
import uwvm2.uwvm.io;
import uwvm2.uwvm.utils.ansies;
import uwvm2.uwvm.wasm.storage;
#define UWVM_MODULE
#define UWVM_MODULE_EXPORT export
#include "wasm_policy.h"
