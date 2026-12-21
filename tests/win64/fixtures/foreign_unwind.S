// Two language-handler patterns from shipping runtimes, with owned code:
//  - LuaJIT (lj_err_unwind_win) unwinds its C frames with RtlUnwindEx and a
//    STATUS_LONGJUMP record whose ExceptionRecord is the original error and
//    whose single parameter is the dispatcher's CONTEXT, not a jump buffer.
//    The target must receive the virtually unwound registers.
//  - Free Pascal's Halt from an unwinding handler: ExitProcess inside a
//    termination call ends the process cleanly; no disposition is returned.
.intel_syntax noprefix
.text
.globl entry
.seh_proc entry
entry:
    push rbx
    .seh_pushreg rbx
    sub rsp, 48
    .seh_stackalloc 48
    .seh_endprologue
    .seh_handler lua_handler, @except, @unwind
    mov ebx, 0x13572468
    mov [rip+target], rsp
    call inner
    mov eax, 1
    jmp done
landing:
    cmp rax, 2
    jne wrong
    cmp rsp, [rip+target]
    jne wrong
    cmp ebx, 0x13572468
    jne wrong
    cmp dword ptr [rip+unwound], 1
    jne wrong
    call exiting
    mov eax, 3
    jmp done
wrong:
    mov eax, 2
done:
    add rsp, 48
    pop rbx
    ret
.seh_endproc

.seh_proc inner
inner:
    push rbx
    .seh_pushreg rbx
    sub rsp, 48
    .seh_stackalloc 48
    .seh_endprologue
    mov ebx, 0x0badf00d
    mov ecx, 0xe24c4a02
    mov edx, 1
    xor r8d, r8d
    xor r9d, r9d
    call [rip+__imp_RaiseException]
    nop
    add rsp, 48
    pop rbx
    ret
.seh_endproc

// (record, frame, context, dispatcher). DISPATCHER_CONTEXT.ContextRecord
// is at +0x28 and HistoryTable at +0x40.
.seh_proc lua_handler
lua_handler:
    sub rsp, 0xd8
    .seh_stackalloc 0xd8
    .seh_endprologue
    test dword ptr [rcx+4], 6
    jnz lua_unwinding
    cmp dword ptr [rcx], 0xe24c4a02
    jne lua_pass
    mov dword ptr [rsp+0x30], 0x80000026
    mov dword ptr [rsp+0x34], 0
    mov [rsp+0x38], rcx
    mov qword ptr [rsp+0x40], 0
    mov dword ptr [rsp+0x48], 1
    mov [rsp+0x50], r8
    mov rax, [r9+0x40]
    mov [rsp+0x28], rax
    mov rax, [r9+0x28]
    mov [rsp+0x20], rax
    mov rcx, rdx
    lea rdx, [rip+landing]
    lea r8, [rsp+0x30]
    mov r9d, 2
    call [rip+__imp_RtlUnwindEx]
    jmp lua_pass
lua_unwinding:
    cmp dword ptr [rcx], 0x80000026
    jne lua_pass
    test dword ptr [rcx+4], 0x20
    jz lua_pass
    mov rax, [rcx+8]
    test rax, rax
    jz lua_pass
    cmp dword ptr [rax], 0xe24c4a02
    jne lua_pass
    mov dword ptr [rip+unwound], 1
lua_pass:
    mov eax, 1
    add rsp, 0xd8
    ret
.seh_endproc

.seh_proc exiting
exiting:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    .seh_handler quitter, @except, @unwind
    mov ecx, 0xe0000001
    mov edx, 1
    xor r8d, r8d
    xor r9d, r9d
    call [rip+__imp_RaiseException]
    nop
    add rsp, 40
    ret
.seh_endproc

.seh_proc quitter
quitter:
    sub rsp, 56
    .seh_stackalloc 56
    .seh_endprologue
    test dword ptr [rcx+4], 6
    jnz quitting
    cmp dword ptr [rcx], 0xe0000001
    jne quit_pass
    mov r8, rcx
    mov rcx, rdx
    lea rdx, [rip+never]
    xor r9d, r9d
    lea rax, [rip+context]
    mov [rsp+32], rax
    mov qword ptr [rsp+40], 0
    call [rip+__imp_RtlUnwindEx]
quit_pass:
    mov eax, 1
    add rsp, 56
    ret
quitting:
    mov ecx, -11
    call [rip+__imp_GetStdHandle]
    mov rcx, rax
    lea rdx, [rip+message]
    mov r8d, 62
    lea r9, [rip+written]
    mov qword ptr [rsp+32], 0
    call [rip+__imp_WriteFile]
    xor ecx, ecx
    call [rip+__imp_ExitProcess]
    mov eax, 0x1504 // never a valid disposition
    add rsp, 56
    ret
.seh_endproc

never:
    mov eax, 4
    ret

.data
message: .ascii "foreign unwind records and exit from a termination handler OK\n"
message_end:

.bss
.p2align 4
context: .zero 0x4d0
target: .quad 0
written: .long 0
unwound: .long 0
