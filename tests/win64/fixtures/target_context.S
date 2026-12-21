// A language handler at the target frame of RtlUnwindEx receives the
// context RtlUnwindEx will install, already holding TargetIp and
// ReturnValue, and may redirect it. GCC's SEH personality (MinGW C++
// exceptions, e.g. in DXVK) passes the frame's return address as TargetIp
// and installs its landing pad and exception registers this way.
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
    .seh_handler installer, @except, @unwind
    mov ebx, 0x13572468
    mov [rip+target], rsp
    call thrower
resume_point:
    // Reached only if the handler's context edits were ignored.
    mov eax, 1
    jmp done
landing:
    cmp rax, 0x2222
    jne wrong
    cmp rdx, 0x3333
    jne wrong
    cmp rsp, [rip+target]
    jne wrong
    cmp ebx, 0x13572468
    jne wrong
    cmp dword ptr [rip+state], 2
    jne wrong
    xor eax, eax
    jmp done
wrong:
    mov eax, 2
done:
    add rsp, 48
    pop rbx
    ret
.seh_endproc

.seh_proc thrower
thrower:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    mov ecx, 0xe0004321
    mov edx, 1
    xor r8d, r8d
    xor r9d, r9d
    call [rip+__imp_RaiseException]
    nop
    add rsp, 40
    ret
.seh_endproc

// rcx record, rdx establisher frame, r8 context, r9 dispatcher context.
.seh_proc installer
installer:
    sub rsp, 56
    .seh_stackalloc 56
    .seh_endprologue
    cmp rdx, [rip+target]
    jne refuse
    test dword ptr [rcx+4], 2
    jne unwinding
    // First pass: unwind to this frame, resuming at its return address.
    mov dword ptr [rip+state], 1
    mov r8, rcx
    mov rcx, rdx
    lea rdx, [rip+resume_point]
    mov r9, 0x1111
    lea rax, [rip+context]
    mov [rsp+32], rax
    mov qword ptr [rsp+40], 0
    call [rip+__imp_RtlUnwindEx]
    jmp refuse
unwinding:
    test dword ptr [rcx+4], 0x20
    je refuse
    lea rax, [rip+resume_point]
    cmp [r8+0xf8], rax
    jne refuse
    cmp qword ptr [r8+0x78], 0x1111
    jne refuse
    lea rax, [rip+landing]
    mov [r8+0xf8], rax
    mov qword ptr [r8+0x78], 0x2222
    mov qword ptr [r8+0x88], 0x3333
    mov dword ptr [rip+state], 2
refuse:
    mov eax, 1
    add rsp, 56
    ret
.seh_endproc

.bss
.p2align 4
context: .zero 0x4d0
target: .quad 0
state: .long 0
