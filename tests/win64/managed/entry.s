# The operating-system entry point of an AMD64 managed executable.
# The separate CLI header identifies the managed MethodDef.
.text
.globl entry
entry:
    jmpq *__imp__CorExeMain(%rip)

.section .clr,"dr"
.globl cli
cli:
    .incbin "payload.bin"
