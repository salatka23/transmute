// Hand-built __CxxFrameHandler4 metadata (the compressed FH4 format MSVC
// emits for x64 since Visual Studio 2019). Clang cannot produce it, so the
// tables are spelled out below. The program checks:
//  - a typed catch by reference (std::logic_error&) of a std::length_error
//    thrown by MSVCP140, binding the object pointer into the frame slot and
//    continuing at a function-relative continuation address (index 0);
//  - an exception passing through a frame whose catch(int) does not match,
//    running its "destroy object" and "destroy object through pointer"
//    unwind actions in state order;
//  - catch(...) whose funclet returns continuation index 1 of two
//    image-relative continuation addresses;
//  - a rethrow from a catch that has no frame handler itself: MSVC leaves it
//    out when nothing in the catch needs cleaning up. The object of the
//    surrounding function is destroyed and its outer try block catches.
// Compressed integers here use the 1-byte form (value << 1) or the 5-byte
// form (0x0f followed by a 32-bit value).
.intel_syntax noprefix

.text
.globl entry
.seh_proc entry
entry:
    sub rsp, 56
    .seh_stackalloc 56
    .seh_endprologue
    call fh4_main
    mov ebx, eax
    test eax, eax
    jnz finish
    mov ecx, -11
    call qword ptr [rip+__imp_GetStdHandle]
    mov rcx, rax
    lea rdx, [rip+ok_text]
    mov r8d, 7
    lea r9, [rsp+40]
    mov qword ptr [rsp+32], 0
    call qword ptr [rip+__imp_WriteFile]
finish:
    mov ecx, ebx
    call qword ptr [rip+__imp_ExitProcess]
    int3
.seh_endproc

// ------------------------------------------------------------- fh4_main
.seh_proc fh4_main
fh4_main:
    push rbx
    .seh_pushreg rbx
    sub rsp, 64
    .seh_stackalloc 64
    .seh_endprologue
    .seh_handler __CxxFrameHandler4, @unwind, @except
    mov qword ptr [rsp+48], 0
main_a_begin:                       // state 0: try A
    lea rcx, [rip+length_text]
    call qword ptr [rip+__imp_?_Xlength_error@std@@YAXPEBD@Z]
    nop
main_a_end:                         // state -1
    mov eax, 10
    jmp main_out
main_cont_a:
    mov rax, qword ptr [rip+caught_ptr]
    test rax, rax
    mov eax, 11
    jz main_out
    mov rax, qword ptr [rip+caught_ptr]
    cmp rax, qword ptr [rsp+48]
    mov eax, 12
    jne main_out
main_b_begin:                       // state 2: try B
    call fh4_inner
    nop
main_b_end:                         // state -1
    mov eax, 13
    jmp main_out
main_bad:
    mov eax, 14
    jmp main_out
main_cont_b:
    cmp dword ptr [rip+caught_all], 1
    mov eax, 15
    jne main_out
    cmp dword ptr [rip+log_count], 2
    mov eax, 16
    jne main_out
    cmp dword ptr [rip+log], 0x22
    mov eax, 17
    jne main_out
    cmp dword ptr [rip+log+4], 0x33
    mov eax, 18
    jne main_out
    cmp dword ptr [rip+inner_caught], 0
    mov eax, 19
    jne main_out
    mov dword ptr [rip+log_count], 0
    call fh4_rethrow
main_out:
    add rsp, 64
    pop rbx
    ret
.seh_handlerdata
    .long funcinfo_main@IMGREL
.text
.seh_endproc

// catch (std::logic_error& e): record &e, continue at index 0.
.seh_proc catch_a
catch_a:
    mov qword ptr [rsp+16], rdx
    push rbp
    .seh_pushreg rbp
    sub rsp, 32
    .seh_stackalloc 32
    .seh_endprologue
    mov rax, qword ptr [rdx+48]
    mov qword ptr [rip+caught_ptr], rax
    xor eax, eax
    add rsp, 32
    pop rbp
    ret
.seh_endproc

// catch (...): continue at index 1.
.seh_proc catch_b
catch_b:
    mov qword ptr [rsp+16], rdx
    push rbp
    .seh_pushreg rbp
    sub rsp, 32
    .seh_stackalloc 32
    .seh_endprologue
    inc dword ptr [rip+caught_all]
    mov eax, 1
    add rsp, 32
    pop rbp
    ret
.seh_endproc

// ----------------------------------------------------------- fh4_rethrow
.seh_proc fh4_rethrow
fh4_rethrow:
    push rbx
    .seh_pushreg rbx
    sub rsp, 64
    .seh_stackalloc 64
    .seh_endprologue
    .seh_handler __CxxFrameHandler4, @unwind, @except
    mov ebx, 0x5a5a
rethrow_s0:                         // state 0: try D
    mov dword ptr [rsp+32], 0x44
rethrow_s1:                         // state 1: [frame+32] is live
    nop
rethrow_s2:                         // state 2: try E
    lea rcx, [rip+range_text]
    call qword ptr [rip+__imp_?_Xout_of_range@std@@YAXPEBD@Z]
    nop
rethrow_s3:                         // state -1
    mov eax, 20
    jmp rethrow_out
rethrow_cont:
    mov eax, 21
    cmp ebx, 0x5a5a
    jne rethrow_out
    mov eax, 22
    cmp dword ptr [rip+rethrown], 1
    jne rethrow_out
    mov eax, 23
    cmp dword ptr [rip+caught_all], 2
    jne rethrow_out
    mov eax, 24
    cmp dword ptr [rip+log_count], 1
    jne rethrow_out
    mov eax, 25
    cmp dword ptr [rip+log], 0x44
    jne rethrow_out
    xor eax, eax
rethrow_out:
    add rsp, 64
    pop rbx
    ret
.seh_handlerdata
    .long funcinfo_rethrow@IMGREL
.text
.seh_endproc

// catch (...) { throw; }
.seh_proc catch_e
catch_e:
    mov qword ptr [rsp+16], rdx
    push rbp
    .seh_pushreg rbp
    sub rsp, 32
    .seh_stackalloc 32
    .seh_endprologue
    inc dword ptr [rip+rethrown]
    xor ecx, ecx
    xor edx, edx
    call qword ptr [rip+__imp__CxxThrowException]
    int3
.seh_endproc

// catch (...): continue at index 0.
.seh_proc catch_d
catch_d:
    mov qword ptr [rsp+16], rdx
    push rbp
    .seh_pushreg rbp
    sub rsp, 32
    .seh_stackalloc 32
    .seh_endprologue
    inc dword ptr [rip+caught_all]
    xor eax, eax
    add rsp, 32
    pop rbp
    ret
.seh_endproc

// ------------------------------------------------------------- fh4_inner
.seh_proc fh4_inner
fh4_inner:
    sub rsp, 72
    .seh_stackalloc 72
    .seh_endprologue
    .seh_handler __CxxFrameHandler4, @unwind, @except
    mov dword ptr [rsp+48], 0x33
    lea rax, [rsp+48]
    mov qword ptr [rsp+40], rax
inner_s0:                           // state 0: *[frame+40] is live
    mov dword ptr [rsp+32], 0x22
inner_s1:                           // state 1: try C, [frame+32] is live
    lea rcx, [rip+range_text]
    call qword ptr [rip+__imp_?_Xout_of_range@std@@YAXPEBD@Z]
    nop
inner_s2:                           // state -1
    add rsp, 72
    ret
inner_cont:
    mov dword ptr [rip+inner_caught], 1
    add rsp, 72
    ret
.seh_handlerdata
    .long funcinfo_inner@IMGREL
.text
.seh_endproc

// catch (int): must not run.
.seh_proc catch_c
catch_c:
    mov qword ptr [rsp+16], rdx
    push rbp
    .seh_pushreg rbp
    sub rsp, 32
    .seh_stackalloc 32
    .seh_endprologue
    mov dword ptr [rip+inner_caught], 2
    xor eax, eax
    add rsp, 32
    pop rbp
    ret
.seh_endproc

// Unwind actions: log the object's first int.
dtor_object:
    mov eax, dword ptr [rcx]
    mov edx, dword ptr [rip+log_count]
    lea r8, [rip+log]
    mov dword ptr [r8+rdx*4], eax
    inc dword ptr [rip+log_count]
    ret

// ------------------------------------------------------------- metadata
// Kept in .text so label differences resolve within one section.
.p2align 2
funcinfo_main:
    .byte 0x18                      // unwind map, try block map
    .long unwind_main@IMGREL
    .long tries_main@IMGREL
    .long ips_main@IMGREL
ips_main:
    .byte 4 << 1
    .byte 0x0f
    .long main_a_begin - fh4_main
    .byte (0 + 1) << 1
    .byte 0x0f
    .long main_a_end - main_a_begin
    .byte 0
    .byte 0x0f
    .long main_b_begin - main_a_end
    .byte (2 + 1) << 1
    .byte 0x0f
    .long main_b_end - main_b_begin
    .byte 0
unwind_main:                        // four states without actions
    .byte 4 << 1
    .byte 0x0f
    .long 1 << 2                    // entry at offset 1: next is -1
    .byte 0x0f
    .long 6 << 2                    // entry at offset 6: next is -1
    .byte 0x0f
    .long 11 << 2
    .byte 0x0f
    .long 16 << 2
tries_main:
    .byte 2 << 1
    .byte 0 << 1, 0 << 1, 1 << 1    // try A: states 0..0, catch state 1
    .long handlers_a@IMGREL
    .byte 2 << 1, 2 << 1, 3 << 1    // try B: states 2..2, catch state 3
    .long handlers_b@IMGREL
handlers_a:
    .byte 1 << 1
    .byte 0x17                      // adjectives, type, catch object, one continuation
    .byte 8 << 1                    // reference
    .long type_logic_error@IMGREL
    .byte 48 << 1
    .long catch_a@IMGREL
    .byte 0x0f
    .long main_cont_a - fh4_main    // function-relative continuation
handlers_b:
    .byte 1 << 1
    .byte 0x28                      // two image-relative continuations
    .long catch_b@IMGREL
    .long main_bad@IMGREL
    .long main_cont_b@IMGREL

.p2align 2
funcinfo_inner:
    .byte 0x18
    .long unwind_inner@IMGREL
    .long tries_inner@IMGREL
    .long ips_inner@IMGREL
ips_inner:
    .byte 3 << 1
    .byte 0x0f
    .long inner_s0 - fh4_inner
    .byte (0 + 1) << 1
    .byte 0x0f
    .long inner_s1 - inner_s0
    .byte (1 + 1) << 1
    .byte 0x0f
    .long inner_s2 - inner_s1
    .byte 0
unwind_inner:
    .byte 3 << 1
    .byte 0x0f                      // offset 1: destroy *[frame+40], next -1
    .long (1 << 2) | 2
    .long dtor_object@IMGREL
    .byte 40 << 1
    .byte 0x0f                      // offset 11: destroy [frame+32], next state 0
    .long (10 << 2) | 1
    .long dtor_object@IMGREL
    .byte 32 << 1
    .byte 0x0f                      // offset 21: catch state, next state 0
    .long 20 << 2
tries_inner:
    .byte 1 << 1
    .byte 1 << 1, 1 << 1, 2 << 1
    .long handlers_c@IMGREL
handlers_c:
    .byte 1 << 1
    .byte 0x12                      // type, one function-relative continuation
    .long type_int@IMGREL
    .long catch_c@IMGREL
    .byte 0x0f
    .long inner_cont - fh4_inner

.p2align 2
funcinfo_rethrow:
    .byte 0x18
    .long unwind_rethrow@IMGREL
    .long tries_rethrow@IMGREL
    .long ips_rethrow@IMGREL
ips_rethrow:
    .byte 4 << 1
    .byte 0x0f
    .long rethrow_s0 - fh4_rethrow
    .byte (0 + 1) << 1
    .byte 0x0f
    .long rethrow_s1 - rethrow_s0
    .byte (1 + 1) << 1
    .byte 0x0f
    .long rethrow_s2 - rethrow_s1
    .byte (2 + 1) << 1
    .byte 0x0f
    .long rethrow_s3 - rethrow_s2
    .byte 0
unwind_rethrow:
    .byte 5 << 1
    .byte 0x0f                      // offset 1: try D, next -1
    .long 1 << 2
    .byte 0x0f                      // offset 6: destroy [frame+32], next state 0
    .long (5 << 2) | 1
    .long dtor_object@IMGREL
    .byte 32 << 1
    .byte 0x0f                      // offset 16: try E, next state 1
    .long 10 << 2
    .byte 0x0f                      // offset 21: catch of E, next state 1
    .long 15 << 2
    .byte 0x0f                      // offset 26: catch of D, next -1
    .long 26 << 2
tries_rethrow:
    .byte 2 << 1
    .byte 2 << 1, 2 << 1, 3 << 1    // try E
    .long handlers_e@IMGREL
    .byte 0 << 1, 3 << 1, 4 << 1    // try D
    .long handlers_d@IMGREL
handlers_e:
    .byte 1 << 1
    .byte 0x10
    .long catch_e@IMGREL
    .byte 0x0f
    .long rethrow_cont - fh4_rethrow
handlers_d:
    .byte 1 << 1
    .byte 0x10
    .long catch_d@IMGREL
    .byte 0x0f
    .long rethrow_cont - fh4_rethrow

.data
.p2align 3
type_logic_error:
    .quad 0, 0
    .asciz ".?AVlogic_error@std@@"
.p2align 3
type_int:
    .quad 0, 0
    .asciz ".H"
.p2align 3
caught_ptr: .quad 0
caught_all: .long 0
inner_caught: .long 0
rethrown: .long 0
log_count: .long 0
log: .long 0, 0, 0, 0
ok_text: .ascii "FH4 OK\n"
length_text: .asciz "length"
range_text: .asciz "range"
