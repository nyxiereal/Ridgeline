# A tick cutoff unwinds Wasmtime without running the C epilogue.
# Calcite calls this instance serially, so every callback starts with an empty stack.
.globaltype __stack_pointer, i32
.functype ridgeline_call (i64, i32, i64, i32) -> (i32)
.globl calcite_v1_on_call
calcite_v1_on_call:
    .functype calcite_v1_on_call (i64, i32, i64, i32) -> (i32)
    i32.const __stack_high
    global.set __stack_pointer
    local.get 0
    local.get 1
    local.get 2
    local.get 3
    call ridgeline_call
    end_function
