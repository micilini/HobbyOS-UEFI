/* SysV to UEFI x64. Terminal path only, IF clear and peers stopped.
 * ResetSystem(type, EFI_SUCCESS, 0, NULL) must not return. Keep a path
 * back to the kernel's emergency reporter for broken firmware. */
.text
.globl efi_reset_call
.type efi_reset_call,@function
efi_reset_call:
    pushq %r12
    pushq %r13
    pushq %r14
    movq %rsp,%r12
    movq %cr3,%r13
    movq %cr4,%r14
    movq %rdx,%r11
    movq %r14,%rax
    orq $0x200,%rax
    movq %rax,%cr4
    movq %rdi,%cr3
    movq %rsi,%rsp
    subq $48,%rsp
    cld
    fninit
    movl $0x1f80,32(%rsp)
    ldmxcsr 32(%rsp)
    xorl %edx,%edx
    xorl %r8d,%r8d
    xorl %r9d,%r9d
    call *%r11
    cli
    cld
    movq %r13,%cr3
    movq %r12,%rsp
    movq %r14,%cr4
    popq %r14
    popq %r13
    popq %r12
    ret
.size efi_reset_call,.-efi_reset_call
.section .note.GNU-stack,"",@progbits
