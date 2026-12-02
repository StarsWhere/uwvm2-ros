#pragma once
// Include at translation-unit scope, before namespace uwvm2::runtime::lib.
// Source-only threaded candidate: no ordinary entry selects this backend.
#include <array>
#include <vector>
#include <string>
#include <span>
#include <memory>
#include <atomic>
#include <uwvm2/utils/thread/stop_token.h>
#ifndef UWVM_MODULE
#include <uwvm2/object/memory/linear/threaded_grow_types.h>
#endif
#include <llvm/CodeGen/MachineFunctionPass.h>
#include <llvm/CodeGen/MachineFrameInfo.h>
#include <llvm/CodeGen/TargetFrameLowering.h>
#include <llvm/CodeGen/TargetRegisterInfo.h>
#include <llvm/CodeGen/TargetSubtargetInfo.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Analysis/InstructionSimplify.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Support/Memory.h>
#include <llvm/Support/Process.h>
#include <llvm/ExecutionEngine/RTDyldMemoryManager.h>
#ifndef UWVM_MODULE
#include <uwvm2/runtime/wasm_threads/thread_group.h>
#endif
#ifndef UWVM_MODULE
#include <uwvm2/uwvm/runtime/initializer/threaded_child_world.h>
#endif
