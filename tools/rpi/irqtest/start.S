	.text
	.globl _start, sec
_start:	mov x19, #0
	b 1f
sec:	mov x19, x0
1:	msr daifset, #15
	mov x1, #(3 << 20)
	msr cpacr_el1, x1
	isb
	adr x1, vec
	msr vbar_el1, x1
	isb
	adrp x1, stacks
	add x1, x1, :lo12:stacks
	add x2, x19, #1
	add x1, x1, x2, lsl #16
	mov sp, x1
	mov x0, x19
	bl cmain
2:	wfi
	b 2b
	.balign 2048
vec:	.rept 4
	.balign 128
	b bad
	.endr
	.balign 128
	b bad
	.balign 128
	b irq
	.balign 128
	b bad
	.balign 128
	b bad
	.rept 8
	.balign 128
	b bad
	.endr
	.balign 128
irq:	sub sp, sp, #192
	stp x0, x1, [sp]
	stp x2, x3, [sp, #16]
	stp x4, x5, [sp, #32]
	stp x6, x7, [sp, #48]
	stp x8, x9, [sp, #64]
	stp x10, x11, [sp, #80]
	stp x12, x13, [sp, #96]
	stp x14, x15, [sp, #112]
	stp x16, x17, [sp, #128]
	stp x18, x30, [sp, #144]
	mrs x0, elr_el1
	mrs x1, spsr_el1
	stp x0, x1, [sp, #160]
	bl cirq
	ldp x0, x1, [sp, #160]
	msr elr_el1, x0
	msr spsr_el1, x1
	ldp x18, x30, [sp, #144]
	ldp x16, x17, [sp, #128]
	ldp x14, x15, [sp, #112]
	ldp x12, x13, [sp, #96]
	ldp x10, x11, [sp, #80]
	ldp x8, x9, [sp, #64]
	ldp x6, x7, [sp, #48]
	ldp x4, x5, [sp, #32]
	ldp x2, x3, [sp, #16]
	ldp x0, x1, [sp]
	add sp, sp, #192
	eret
bad:	mrs x0, esr_el1
	mrs x1, elr_el1
	mrs x2, far_el1
	bl cbad
