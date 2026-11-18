// AAPCS64 glue for the x86_64 bridge (see x64.h).

// void dx64_call_host(void *fn, struct hostcall *hc)
// struct hostcall: x[8] @0, x8 @64, nstack @72, q[8] @80, stack[64] @208,
//                  rx[2] @720, rq[4] @736
    .text
    .globl _dx64_call_host
    .p2align 2
_dx64_call_host:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    mov x19, x1
    mov x20, x0
    ldr x9, [x19, #72]
    add x10, x9, #1
    lsr x10, x10, #1
    lsl x10, x10, #4
    sub sp, sp, x10
    add x11, x19, #208
    mov x12, sp
1:  cbz x9, 2f
    ldr x13, [x11], #8
    str x13, [x12], #8
    sub x9, x9, #1
    b 1b
2:  ldp q0, q1, [x19, #80]
    ldp q2, q3, [x19, #112]
    ldp q4, q5, [x19, #144]
    ldp q6, q7, [x19, #176]
    ldr x8, [x19, #64]
    ldp x0, x1, [x19, #0]
    ldp x2, x3, [x19, #16]
    ldp x4, x5, [x19, #32]
    ldp x6, x7, [x19, #48]
    blr x20
    add x9, x19, #720
    stp x0, x1, [x9]
    stp q0, q1, [x9, #16]
    stp q2, q3, [x9, #48]
    mov sp, x29
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    ret

// Host code called a guest function: the fault handler redirected the call
// here with the target in x16; arguments and lr are untouched.
// struct cbframe: x[8] @0, x8 @64, lr @72, q[8] @80, target @208,
//                 stackargs @216, rx[2] @224, rq[4] @240, frame record @304
    .globl _dx64_guest_entry
    .p2align 2
_dx64_guest_entry:
    sub sp, sp, #320
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x30, [sp, #64]
    stp q0, q1, [sp, #80]
    stp q2, q3, [sp, #112]
    stp q4, q5, [sp, #144]
    stp q6, q7, [sp, #176]
    add x9, sp, #320
    stp x16, x9, [sp, #208]
    stp x29, x30, [sp, #304]
    add x29, sp, #304
    mov x0, sp
    bl _dx64_guest_callback
    ldp x0, x1, [sp, #224]
    ldp q0, q1, [sp, #240]
    ldp q2, q3, [sp, #272]
    ldr x30, [sp, #72]
    ldr x29, [sp, #304]
    add sp, sp, #320
    ret

// Host-callable thunks for guest functions handed to host APIs (qsort
// comparators, CFAllocator callbacks, ...): stub i enters the guest at
// dx64_thunk_targets[i] like a faulting call would, minus the signal.
    .globl _dx64_thunks
    .p2align 4
_dx64_thunks:
    .set thunk_i, 0
    .rept 1024
    adrp x16, _dx64_thunk_targets@PAGE
    add x16, x16, _dx64_thunk_targets@PAGEOFF
    ldr x16, [x16, #(thunk_i * 8)]
    b _dx64_guest_entry
    .set thunk_i, thunk_i + 1
    .endr
