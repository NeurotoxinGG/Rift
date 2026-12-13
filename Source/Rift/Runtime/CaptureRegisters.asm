; Saves the callee-saved integer registers, where compiled code may keep references across a call, for the
; collector's conservative scan. Returns the caller's stack pointer. A leaf that leaves the stack alone.
.code
RiftCaptureRegisters PROC
    mov [rcx], rbx
    mov [rcx+8], rbp
    mov [rcx+16], rdi
    mov [rcx+24], rsi
    mov [rcx+32], r12
    mov [rcx+40], r13
    mov [rcx+48], r14
    mov [rcx+56], r15
    lea rax, [rsp+8]
    ret
RiftCaptureRegisters ENDP
END
