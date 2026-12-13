module;
#include <cstddef>
#include <cstdint>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
export module uwvm2.runtime.compiler.llvm_jit.compile_all_from_uwvm.translate.memtag_check_ir;
import uwvm2.extension.memtag.instruction;
#define UWVM_MODULE
#define UWVM_MODULE_EXPORT export
#include "memtag_check_ir.h"
