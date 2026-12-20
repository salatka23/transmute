// Owned Win64 language handlers exercise a nonlocal transfer from the first
// pass and an explicit unwind from an ordinary guest call. The same saved RBX
// and target stack must survive both. No CRT or vendor headers are required.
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
    .seh_handler catcher, @except, @unwind
    mov ebx, 0x12345678
    mov [rip+target], rsp
    call inner
    mov eax, 1
    jmp done
landing:
    mov rcx, 0x123456789abcdef0
    cmp rax, rcx
    jne wrong_return
    cmp rsp, [rip+target]
    jne wrong_return
    cmp ebx, 0x12345678
    jne wrong_return
    cmp dword ptr [rip+phase], 1
    je second
    cmp dword ptr [rip+trace], 123
    jne wrong_trace
    mov dword ptr [rip+phase], 1
    mov dword ptr [rip+trace], 0
    call inner
    mov eax, 2
    jmp done
second:
    cmp dword ptr [rip+trace], 23
    jne wrong_trace
    lea rcx, [rip+context]
    call [rip+__imp_RtlCaptureContext]
    cmp dword ptr [rip+phase], 2
    je restored
    mov dword ptr [rip+phase], 2
    mov qword ptr [rip+context+0x78], 0x314159
    xor ebx, ebx
    lea rcx, [rip+context]
    xor edx, edx
    call [rip+__imp_RtlRestoreContext]
    mov eax, 3
    jmp done
restored:
    cmp rax, 0x314159
    jne wrong_return
    cmp ebx, 0x12345678
    jne wrong_return
    lea rcx, [rip+context]
    lea rdx, [rip+record]
    mov dword ptr [rdx], 0x80000029
    mov dword ptr [rdx+24], 1
    lea rax, [rip+consolidate]
    mov [rdx+32], rax
    call [rip+__imp_RtlRestoreContext]
    mov eax, 6
    jmp done
final:
    cmp dword ptr [rip+phase], 3
    jne wrong_trace
    cmp rax, 0x314159
    jne wrong_return
    xor eax, eax
    jmp done
wrong_trace:
    mov eax, 4
    jmp done
wrong_return:
    mov eax, 5
done:
    add rsp, 48
    pop rbx
    ret
.seh_endproc

consolidate:
    lea rax, [rip+record]
    cmp rax, rcx
    jne invalid_record
    mov dword ptr [rip+phase], 3
    lea rax, [rip+final]
    ret
invalid_record:
    xor eax, eax
    ret

.seh_proc inner
inner:
    push rbx
    .seh_pushreg rbx
    sub rsp, 48
    .seh_stackalloc 48
    .seh_endprologue
    .seh_handler cleanup, @unwind
    mov ebx, 0x55443322
    cmp dword ptr [rip+phase], 0
    jne direct
    mov ecx, 0xe0001234
    mov edx, 1
    xor r8d, r8d
    xor r9d, r9d
    call [rip+__imp_RaiseException]
    nop
    jmp inner_end
direct:
    mov rcx, [rip+target]
    lea rdx, [rip+landing]
    xor r8d, r8d
    mov r9, 0x123456789abcdef0
    lea rax, [rip+context]
    mov [rsp+32], rax
    mov qword ptr [rsp+40], 0
    call [rip+__imp_RtlUnwindEx]
    nop
inner_end:
    add rsp, 48
    pop rbx
    ret
.seh_endproc

// Require EXCEPTION_UNWINDING on the inner frame and TARGET_UNWIND on
// precisely the final frame. The first-pass handler supplies the target.
cleanup:
    mov eax, [rcx+4]
    and eax, 0x22
    cmp eax, 2
    jne fail
    imul eax, [rip+trace], 10
    add eax, 2
    mov [rip+trace], eax
    mov eax, 1
    ret
fail:
    mov dword ptr [rip+trace], 99
    mov eax, 1
    ret

.seh_proc catcher
catcher:
    sub rsp, 56
    .seh_stackalloc 56
    .seh_endprologue
    cmp rdx, [rip+target]
    jne bad
    test dword ptr [rcx+4], 2
    jne terminating
    cmp dword ptr [rcx], 0xe0001234
    jne bad
    mov dword ptr [rip+trace], 1
    mov r8, rcx
    mov rcx, rdx
    lea rdx, [rip+landing]
    mov r9, 0x123456789abcdef0
    lea rax, [rip+context]
    mov [rsp+32], rax
    mov qword ptr [rsp+40], 0
    call [rip+__imp_RtlUnwindEx]
bad:
    mov dword ptr [rip+trace], 99
    jmp handler_end
terminating:
    test dword ptr [rcx+4], 0x20
    je bad
    lea rax, [rip+landing]
    cmp [r9+32], rax
    jne bad
    imul eax, [rip+trace], 10
    add eax, 3
    mov [rip+trace], eax
handler_end:
    mov eax, 1
    add rsp, 56
    ret
.seh_endproc

.bss
.p2align 4
context: .zero 0x4d0
record: .zero 0x98
target: .quad 0
trace: .long 0
phase: .long 0
