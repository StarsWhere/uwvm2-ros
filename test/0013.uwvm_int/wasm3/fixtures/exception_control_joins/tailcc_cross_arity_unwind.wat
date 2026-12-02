(module
 (tag $e (param i64))

 ;; Narrow thrower/returner (0 stack args on ARM32).
 (func $narrow_leaf (param $v i64) (param $do_throw i32) (result i64)
  local.get $do_throw
  if
   local.get $v
   throw $e
  end
  local.get $v
  i64.const 1000
  i64.add)

 ;; Wide thrower/returner (8 x i64 + i32: spills to stack on ARM32/x86/AArch64).
 (func $wide8_leaf
  (param $a0 i64) (param $a1 i64) (param $a2 i64) (param $a3 i64)
  (param $a4 i64) (param $a5 i64) (param $a6 i64) (param $a7 i64)
  (param $do_throw i32) (result i64)
  (local $sum i64)
  local.get $a0
  local.get $a1
  i64.add
  local.get $a2
  i64.add
  local.get $a3
  i64.add
  local.get $a4
  i64.add
  local.get $a5
  i64.add
  local.get $a6
  i64.add
  local.get $a7
  i64.add
  local.set $sum
  local.get $do_throw
  if
   local.get $sum
   throw $e
  end
  local.get $sum
  i64.const 2000
  i64.add)

 ;; Exact Rust ___rust_start_panic -> _Unwind_RaiseException shape:
 ;; shrinking return_call from 2x i64 + i32 (8+ stack bytes on ARM32) to narrow.
 (func $shrink_2_to_narrow (param $a i64) (param $b i64) (param $do_throw i32) (result i64)
  local.get $a
  local.get $b
  i64.add
  local.get $do_throw
  return_call $narrow_leaf)

 ;; Wide shrinking return_call (8x i64 + i32 -> narrow).
 (func $shrink_8_to_narrow
  (param $a0 i64) (param $a1 i64) (param $a2 i64) (param $a3 i64)
  (param $a4 i64) (param $a5 i64) (param $a6 i64) (param $a7 i64)
  (param $do_throw i32) (result i64)
  local.get $a0
  local.get $a1
  i64.add
  local.get $a2
  i64.add
  local.get $a3
  i64.add
  local.get $a4
  i64.add
  local.get $a5
  i64.add
  local.get $a6
  i64.add
  local.get $a7
  i64.add
  local.get $do_throw
  return_call $narrow_leaf)

 ;; Growing return_call (narrow -> 8x i64 + i32).
 (func $grow_narrow_to_8 (param $base i64) (param $do_throw i32) (result i64)
  local.get $base
  local.get $base i64.const 1 i64.add
  local.get $base i64.const 2 i64.add
  local.get $base i64.const 3 i64.add
  local.get $base i64.const 4 i64.add
  local.get $base i64.const 5 i64.add
  local.get $base i64.const 6 i64.add
  local.get $base i64.const 7 i64.add
  local.get $do_throw
  return_call $wide8_leaf)

 ;; Multi-hop chain: wide8 -> grow_narrow_to_8 (shrink) -> wide8_leaf (grow).
 (func $hop_shrink_then_grow
  (param $a0 i64) (param $a1 i64) (param $a2 i64) (param $a3 i64)
  (param $a4 i64) (param $a5 i64) (param $a6 i64) (param $a7 i64)
  (param $do_throw i32) (result i64)
  local.get $a0
  local.get $a7
  i64.add
  local.get $do_throw
  return_call $grow_narrow_to_8)

 ;; Non-catching middle callers (unwound through during exception propagation).
 (func $middle_shrink2 (param $a i64) (param $b i64) (param $do_throw i32) (result i64)
  local.get $a
  local.get $b
  local.get $do_throw
  call $shrink_2_to_narrow)

 (func $middle_grow (param $base i64) (param $do_throw i32) (result i64)
  local.get $base
  local.get $do_throw
  call $grow_narrow_to_8)

 (func $middle_hop (param $seed i64) (param $do_throw i32) (result i64)
  local.get $seed
  i64.const 10
  i64.const 20
  i64.const 30
  i64.const 40
  i64.const 50
  i64.const 60
  local.get $seed i64.const 5 i64.add
  local.get $do_throw
  call $hop_shrink_then_grow)

 (func (export "_start")
  (local $i i32)
  (local $acc i64)
  (local $guard0 i64)
  (local $guard1 i64)
  (local $guard2 i64)
  (local $caught i64)

  i64.const 0x1122334455667788
  local.set $guard0
  i64.const 0x2233445566778899
  local.set $guard1
  i64.const 0x33445566778899aa
  local.set $guard2

  ;; 1. Unwind through middle caller across 2x i64 -> narrow shrinking tail call.
  block $c1 (result i64)
   try_table (catch $e $c1)
    i64.const 30
    i64.const 12
    i32.const 1
    call $middle_shrink2
    drop
   end
   unreachable
  end
  i64.const 42
  i64.ne
  if unreachable end

  ;; 2. Unwind through middle caller across narrow -> 8x i64 growing tail call.
  block $c2 (result i64)
   try_table (catch $e $c2)
    i64.const 10
    i32.const 1
    call $middle_grow
    drop
   end
   unreachable
  end
  ;; 10+11+12+13+14+15+16+17 = 108
  i64.const 108
  i64.ne
  if unreachable end

  ;; 3. Direct landing pad in caller with wide8 -> narrow shrinking tail call.
  block $c3 (result i64)
   try_table (catch $e $c3)
    i64.const 1 i64.const 2 i64.const 3 i64.const 4
    i64.const 5 i64.const 6 i64.const 7 i64.const 8
    i32.const 1
    call $shrink_8_to_narrow
    drop
   end
   unreachable
  end
  i64.const 36
  i64.ne
  if unreachable end

  ;; 4. Direct landing pad across multi-hop shrink-then-grow chain.
  block $c4 (result i64)
   try_table (catch $e $c4)
    i64.const 3
    i32.const 1
    call $middle_hop
    drop
   end
   unreachable
  end
  ;; base = 3 + (3 + 5) = 11; 11..18 sum = 116
  i64.const 116
  i64.ne
  if unreachable end

  ;; 5. Normal return paths interleaved with throws.
  i64.const 100
  i64.const 23
  i32.const 0
  call $middle_shrink2
  i64.const 1123
  i64.ne
  if unreachable end

  i64.const 1
  i32.const 0
  call $middle_grow
  ;; 1..8 = 36, + 2000 = 2036
  i64.const 2036
  i64.ne
  if unreachable end

  ;; 6. Repeated catch loop (256 iterations) to verify zero SP leak per catch.
  i32.const 0
  local.set $i
  i64.const 0
  local.set $acc
  loop $loop
   block $c_shrink (result i64)
    try_table (catch $e $c_shrink)
     local.get $i
     i64.extend_i32_u
     i64.const 5
     i32.const 1
     call $shrink_2_to_narrow
     drop
    end
    unreachable
   end
   local.set $caught
   local.get $acc
   local.get $caught
   i64.add
   local.set $acc

   block $c_grow (result i64)
    try_table (catch $e $c_grow)
     local.get $i
     i64.extend_i32_u
     i32.const 1
     call $grow_narrow_to_8
     drop
    end
    unreachable
   end
   local.set $caught
   local.get $acc
   local.get $caught
   i64.add
   local.set $acc

   local.get $i
   i32.const 1
   i32.add
   local.tee $i
   i32.const 256
   i32.lt_u
   br_if $loop
  end

  ;; Sum for i=0..255: (i + 5) + (8*i + 28) = 9*i + 33
  ;; Total = 9 * (255 * 256 / 2) + 33 * 256 = 293760 + 8448 = 302208
  local.get $acc
  i64.const 302208
  i64.ne
  if unreachable end

  ;; Verify guard locals survived every landing pad intact.
  local.get $guard0
  i64.const 0x1122334455667788
  i64.ne
  if unreachable end
  local.get $guard1
  i64.const 0x2233445566778899
  i64.ne
  if unreachable end
  local.get $guard2
  i64.const 0x33445566778899aa
  i64.ne
  if unreachable end))
