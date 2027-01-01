/* Relocate a position-independent transition below the VGA aperture.
 * SysV: output, capacity, physical address. This function only copies
 * bytes. The privileged entry is separate and has no return path. */
.text
.code64
.globl legacy_reset_stage
.type legacy_reset_stage,@function
legacy_reset_stage:
    xorl %eax,%eax
    movl $(.Lend-.Lpage),%ecx
    cmpq %rcx,%rsi
    jb .Ldone
    testl $4095,%edx
    jnz .Ldone
    cmpl $0x1000,%edx
    jb .Ldone
    cmpl $0xa0000,%edx
    jae .Ldone
    movq %rdi,%r8
    leaq .Lpage(%rip),%rsi
    cld
    rep movsb
    leal (.Lgdt-.Lpage)(%rdx),%eax
    movl %eax,(.Lgdtr+2-.Lpage)(%r8)
    leal (.Lcompat-.Lpage)(%rdx),%eax
    movl %eax,(.Ltarget-.Lpage)(%r8)
    leal (.Lflat-.Lpage)(%rdx),%eax
    movl %eax,(.Lreload-.Lpage)(%r8)
    movw %dx,(.Lsmall+2-.Lpage)(%r8)
    movl %edx,%eax
    shrl $16,%eax
    movb %al,(.Lsmall+4-.Lpage)(%r8)
    shrl $4,%edx
    movw %dx,(.Lreal_segment-.Lpage)(%r8)
    movl $(.Lend-.Lpage),%eax
.Ldone:
    ret
.size legacy_reset_stage,.-legacy_reset_stage

/* Refuse a foreign address space or CPU state not handled on the way
 * out of IA-32e (LA57, VMXE, SMXE, PCID, CET, UINTR or SVM). */
.globl legacy_reset_controls
.type legacy_reset_controls,@function
legacy_reset_controls:
    xorl %eax,%eax
    movq %cr3,%rdx
    cmpq %rdi,%rdx
    jne .Lreturn
    movq %cr4,%rdx
    testl $((1<<12)|(1<<13)|(1<<14)|(1<<17)|(1<<23)|(1<<25)),%edx
    jnz .Lreturn
    movl $0xc0000080,%ecx
    rdmsr
    testl $0x1000,%eax
    sete %al
    movzbl %al,%eax
.Lreturn:
    ret
.size legacy_reset_controls,.-legacy_reset_controls

.globl legacy_reset_enter
.type legacy_reset_enter,@function
legacy_reset_enter:
    cli
    cld
    movl %esi,%ebx
    movq %rdi,%cr3
    jmp *%rbx
.size legacy_reset_enter,.-legacy_reset_enter

/* The low copy executes with interrupts off and the other CPUs parked.
 * No push, call or stack load while changing modes. The descriptor
 * accessed bits start set so the CPU need not modify the RX page. */
.section .rodata,"a",@progbits
.balign 16
.Lpage:
    movb $0x8f,%al                 /* Mask NMI and select CMOS shutdown byte */
    outb %al,$0x70
    xorl %eax,%eax
    outb %al,$0x71                 /* Request ordinary POST */
    lgdt .Lgdtr(%rip)
    ljmpl *.Ltarget(%rip)
.code32
.Lcompat:
    movw $0x10,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%ss
    movl %cr0,%eax
    andl $0x7fffffff,%eax           /* Leave IA-32e from compatibility mode */
    movl %eax,%cr0
    ljmpl *(.Lreload-.Lpage)(%ebx)
.Lflat:
    xorl %eax,%eax
    movl %eax,%cr3
    movl %eax,%cr4
    movl $0xc0000080,%ecx
    rdmsr
    andl $0xfffff6fe,%eax           /* Clear LME, NXE and SCE */
    wrmsr
    movw $0,0x472                  /* Cold start in the validated BDA */
    movl %cr0,%eax
    orl $0x40000000,%eax
    andl $0xdfffffff,%eax
    movl %eax,%cr0
    wbinvd
    lidtl (.Lidtr-.Lpage)(%ebx)
    ljmpl $0x18,$(.Lsmall_entry-.Lpage)
.code16
.Lsmall_entry:
    movw $0x20,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%fs
    movw %ax,%gs
    movw %ax,%ss
    movl $0x60000010,%eax
    movl %eax,%cr0
    .byte 0xea
    .short .Lreal-.Lpage
.Lreal_segment:
    .short 0
.Lreal:
    movw %cs,%ax
    movw %ax,%ss
    movw $4096,%sp
    xorw %ax,%ax
    movw %ax,%ds
    movw %ax,%es
    movw %ax,%fs
    movw %ax,%gs
    ljmp $0xf000,$0xfff0

.balign 8
.Lgdt:
    .quad 0
    .quad 0x00cf9b000000ffff
    .quad 0x00cf93000000ffff
.Lsmall:
    .quad 0x00009b000000ffff
    .quad 0x000093000000ffff
.Lgdtr:
    .short .Lgdtr-.Lgdt-1
    .quad 0
.Lidtr:
    .short 1023
    .long 0
.Ltarget:
    .long 0
    .short 8
.Lreload:
    .long 0
    .short 8
.Lend:
.code64
.section .note.GNU-stack,"",@progbits
