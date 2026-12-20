// Owned Win64 AMD64 jump buffer client. All state checks are in guest code.
// The normal, callback and RtlRestoreContext cases share a continuation.
.intel_syntax noprefix
.text

.macro seed reg, value
    mov eax,\value
    movd \reg,eax
    pshufd \reg,\reg,0
.endm
.macro verify reg, value
    seed xmm0,\value
    pcmpeqb xmm0,\reg
    pmovmskb eax,xmm0
    cmp eax,65535
    jne bad_vector
.endm

.globl entry
.seh_proc entry
entry:
    sub rsp,40
    .seh_stackalloc 40
    .seh_endprologue
    mov [rip+mode],ecx
    mov [rip+expected_stack],rsp
    mov ebx,0x11223344
    mov ebp,0x22334455
    mov esi,0x33445566
    mov edi,0x44556677
    mov r12d,0x1234
    mov r13d,0x2345
    mov r14d,0x3456
    mov r15d,0x4567
    seed xmm6,6
    seed xmm7,7
    seed xmm8,8
    seed xmm9,9
    seed xmm10,10
    seed xmm11,11
    seed xmm12,12
    seed xmm13,13
    seed xmm14,14
    seed xmm15,15
    ldmxcsr [rip+rounding]
    fldcw [rip+control]
    lea rcx,[rip+buffer]
    mov rdx,rsp
    cmp dword ptr [rip+mode],1
    jne legacy
    call [rip+__imp___intrinsic_setjmp]
    jmp captured
legacy:
    cmp dword ptr [rip+mode],3
    jne framed
    xor edx,edx
framed:
    call [rip+__imp__setjmp]
captured:
    test eax,eax
    jnz returned
    cmp [rip+buffer+8],rbx
    jne bad_buffer
    cmp [rip+buffer+16],rsp
    jne bad_buffer
    cmp [rip+buffer+72],r15
    jne bad_buffer
    cmp dword ptr [rip+buffer+88],0x3f80
    jne bad_buffer
    cmp word ptr [rip+buffer+92],0x077f
    jne bad_buffer
    cmp dword ptr [rip+buffer+252],15
    jne bad_buffer
    cmp dword ptr [rip+mode],3
    je frameless
    cmp [rip+buffer],rsp
    jne bad_buffer
    jmp scramble
frameless:
    cmp qword ptr [rip+buffer],0
    jne bad_buffer
scramble:
    xor ebx,ebx
    xor ebp,ebp
    xor esi,esi
    xor edi,edi
    xor r12d,r12d
    xor r13d,r13d
    xor r14d,r14d
    xor r15d,r15d
    pxor xmm6,xmm6
    pxor xmm7,xmm7
    pxor xmm8,xmm8
    pxor xmm9,xmm9
    pxor xmm10,xmm10
    pxor xmm11,xmm11
    pxor xmm12,xmm12
    pxor xmm13,xmm13
    pxor xmm14,xmm14
    pxor xmm15,xmm15
    ldmxcsr [rip+nearest]
    fldcw [rip+default_control]
    cmp dword ptr [rip+mode],2
    je restore
    cmp dword ptr [rip+mode],3
    je bridge
    cmp dword ptr [rip+mode],4
    je bridge
    cmp dword ptr [rip+mode],5
    jne regular
    mov qword ptr [rip+buffer+16],0
regular:
    call inner
    jmp bad_return
bridge:
    lea rcx,[rip+once]
    lea rdx,[rip+inner]
    xor r8d,r8d
    xor r9d,r9d
    call [rip+__imp_InitOnceExecuteOnce]
    jmp bad_return
restore:
    lea rcx,[rip+context]
    call [rip+__imp_RtlCaptureContext]
    lea rcx,[rip+context]
    mov qword ptr [rcx+0x78],37
    lea rdx,[rip+record]
    mov dword ptr [rdx],0x80000026
    mov dword ptr [rdx+24],1
    lea rax,[rip+buffer]
    mov [rdx+32],rax
    call [rip+__imp_RtlRestoreContext]
    jmp bad_return

returned:
    cmp rsp,[rip+expected_stack]
    jne bad_registers
    cmp ebx,0x11223344
    jne bad_registers
    cmp ebp,0x22334455
    jne bad_registers
    cmp esi,0x33445566
    jne bad_registers
    cmp edi,0x44556677
    jne bad_registers
    cmp r12d,0x1234
    jne bad_registers
    cmp r13d,0x2345
    jne bad_registers
    cmp r14d,0x3456
    jne bad_registers
    cmp r15d,0x4567
    jne bad_registers
    mov ecx,[rip+mode]
    lea rdx,[rip+expected]
    cmp eax,[rdx+rcx*4]
    jne bad_return
    lea rdx,[rip+cleanups]
    mov eax,[rip+executed]
    cmp eax,[rdx+rcx*4]
    jne bad_unwind
    cmp qword ptr [rip+once],0
    jne bad_unwind
    verify xmm6,6
    verify xmm7,7
    verify xmm8,8
    verify xmm9,9
    verify xmm10,10
    verify xmm11,11
    verify xmm12,12
    verify xmm13,13
    verify xmm14,14
    verify xmm15,15
    stmxcsr [rsp+32]
    cmp dword ptr [rsp+32],0x3f80
    jne bad_control
    fnstcw [rsp+32]
    cmp word ptr [rsp+32],0x077f
    jne bad_control
    xor eax,eax
    jmp done
bad_return:
    mov eax,1
    jmp done
bad_buffer:
    mov eax,2
    jmp done
bad_registers:
    mov eax,3
    jmp done
bad_vector:
    mov eax,4
    jmp done
bad_control:
    mov eax,5
    jmp done
bad_unwind:
    mov eax,6
done:
    add rsp,40
    ret
.seh_endproc

.seh_proc inner
inner:
    sub rsp,40
    .seh_stackalloc 40
    .seh_endprologue
    .seh_handler cleanup,@unwind
    lea rcx,[rip+buffer]
    xor edx,edx
    cmp dword ptr [rip+mode],0
    je jump
    mov edx,0x81234567
jump:
    call [rip+__imp_longjmp]
    nop
    add rsp,40
    ret
.seh_endproc

cleanup:
    cmp dword ptr [rcx],0x80000026
    jne reject
    test dword ptr [rcx+4],2
    je reject
    lea rax,[rip+buffer]
    cmp [rcx+32],rax
    jne reject
    add dword ptr [rip+executed],1
    mov eax,1
    ret
reject:
    xor eax,eax
    ret

.data
.p2align 4
buffer: .zero 256
context: .zero 1232
record: .zero 152
expected_stack: .quad 0
once: .quad 0
mode: .long 0
executed: .long 0
rounding: .long 0x3f80
nearest: .long 0x1f80
control: .short 0x077f
default_control: .short 0x037f
expected: .long 1,0x81234567,37,0x81234567,0x81234567
cleanups: .long 1,1,0,0,1
