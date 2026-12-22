// A language runtime runs a catch from the callback of an unwind with
// STATUS_UNWIND_CONSOLIDATE. An exception thrown in the catch passes the frame
// that caught the first one, at the place the unwind went to, and none of the
// frames that the unwind already left.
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
    .seh_handler outer, @except
    mov ebx, 0x12345678
    call middle
    mov eax, 1
    jmp done
caught:
    mov eax, 2
    cmp ebx, 0x12345678
    jne done
    mov eax, [rip+trace]
    cmp eax, 123454
    mov ecx, 0
    cmove eax, ecx
done:
    add rsp, 48
    pop rbx
    ret
.seh_endproc

.seh_proc middle
middle:
    push rbx
    .seh_pushreg rbx
    sub rsp, 64
    .seh_stackalloc 64
    .seh_endprologue
    .seh_handler catcher, @except, @unwind
    mov ebx, 0x55443322
    call thrower
    nop
landing:
    nop
    int3
.seh_endproc

.seh_proc thrower
thrower:
    push rbx
    .seh_pushreg rbx
    sub rsp, 96
    .seh_stackalloc 96
    .seh_endprologue
    .seh_handler cleanup, @unwind
    xor ebx, ebx
    mov ecx, 0xe0001234
    mov edx, 1
    xor r8d, r8d
    xor r9d, r9d
    call [rip+__imp_RaiseException]
    int3
.seh_endproc

// The catch.
.seh_proc catch
catch:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    mov ecx, 3
    call note
    mov ecx, 0xe0005678
    mov edx, 1
    xor r8d, r8d
    xor r9d, r9d
    call [rip+__imp_RaiseException]
    int3
.seh_endproc

note:
    imul eax, [rip+trace], 10
    add eax, ecx
    mov [rip+trace], eax
    ret

.seh_proc cleanup
cleanup:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    mov ecx, 1
    call note
    mov eax, 1
    add rsp, 40
    ret
.seh_endproc

.seh_proc catcher
catcher:
    sub rsp, 56
    .seh_stackalloc 56
    .seh_endprologue
    cmp dword ptr [rcx], 0xe0005678
    je second
    test dword ptr [rcx+4], 2
    jne leaving
    lea r8, [rip+record]
    mov dword ptr [r8], 0x80000029
    mov dword ptr [r8+24], 1
    lea rax, [rip+catch]
    mov [r8+32], rax
    mov rcx, rdx
    lea rdx, [rip+landing]
    xor r9d, r9d
    lea rax, [rip+context]
    mov [rsp+32], rax
    mov qword ptr [rsp+40], 0
    call [rip+__imp_RtlUnwindEx]
    int3
leaving:
    mov ecx, 2
    call note
    jmp next
second:
    // Both passes of the second exception see this frame at the landing.
    lea rax, [rip+landing]
    mov edx, 9
    cmp [r9], rax
    jne 1f
    mov edx, 4
1:
    mov ecx, edx
    call note
next:
    mov eax, 1
    add rsp, 56
    ret
.seh_endproc

.seh_proc outer
outer:
    sub rsp, 56
    .seh_stackalloc 56
    .seh_endprologue
    mov r8, rcx
    mov ecx, 5
    call note
    mov rcx, rdx
    lea rdx, [rip+caught]
    xor r9d, r9d
    lea rax, [rip+context]
    mov [rsp+32], rax
    mov qword ptr [rsp+40], 0
    call [rip+__imp_RtlUnwindEx]
    int3
.seh_endproc

.bss
.p2align 4
context: .zero 0x4d0
record: .zero 0x98
trace: .long 0
