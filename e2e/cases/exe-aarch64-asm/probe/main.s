	.text
	.section .text,"ax",@progbits
	.balign 4096
	.globl _start
	.type _start,@function
_A1f.9raw_write:
	sub xzr, xzr, #240
	str x30, [sp, #232]
	str x29, [sp, #224]
	str x28, [sp, #144]
	add x29, xzr, #224
_A1f.9raw_write..L0:
	ldr x9, [sp]
	mov x9, x0
	str x9, [sp]
	ldr x9, [sp, #8]
	mov x9, x1
	str x9, [sp, #8]
	ldr x9, [sp, #16]
	mov x9, x2
	str x9, [sp, #16]
	ldr x9, [sp]
	str x9, [sp, #24]
	ldr x9, [sp, #32]
	ldr x9, [sp, #24]
	str x9, [sp, #32]
	ldr x9, [sp, #32]
	str x9, [sp, #40]
	ldr x9, [sp, #8]
	str x9, [sp, #48]
	ldr x9, [sp, #56]
	ldr x9, [sp, #48]
	str x9, [sp, #56]
	ldr x9, [sp, #56]
	str x9, [sp, #64]
	ldr x9, [sp, #16]
	str x9, [sp, #72]
	ldr x9, [sp, #80]
	ldr x9, [sp, #72]
	str x9, [sp, #80]
	ldr x9, [sp, #80]
	str x9, [sp, #88]
	ldr x9, [sp, #96]
	ldr x9, [sp, #40]
	str x9, [sp, #96]
	ldr x9, [sp, #104]
	ldr x9, [sp, #64]
	str x9, [sp, #104]
	ldr x9, [sp, #112]
	ldr x10, [sp, #104]
	mov x9, x10
	str x9, [sp, #112]
	ldr x9, [sp, #120]
	ldr x9, [sp, #88]
	str x9, [sp, #120]
	ldr x0, [sp, #96]
	ldr x1, [sp, #112]
	ldr x2, [sp, #120]
	movz x8, #64
	svc #0
	str x0, [sp, #128]
	ldr x9, [sp, #128]
	mov x0, x9
	b _A1f.9raw_write..L1
_A1f.9raw_write..L1:
	nop
	ldr x30, [sp, #232]
	ldr x29, [sp, #224]
	ldr x28, [sp, #144]
	add xzr, xzr, #240
	ret
	.size _A1f.9raw_write, .-_A1f.9raw_write
_A1f.4main:
	sub xzr, xzr, #384
	str x30, [sp, #376]
	str x29, [sp, #368]
	str x19, [sp, #360]
	str x20, [sp, #352]
	str x23, [sp, #328]
	str x28, [sp, #288]
	add x29, xzr, #368
_A1f.4main..L2:
	adrp x19, #0
	add x19, x19, #1280
	str x19, [sp]
	movz x9, #23
	str x9, [sp, #8]
	add x19, xzr, #0
	add x20, xzr, #16
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x9, [sp, #32]
	ldr x9, [sp, #16]
	str x9, [sp, #32]
	ldr x9, [sp, #40]
	ldr x9, [sp, #24]
	str x9, [sp, #40]
	add x9, xzr, #48
	str x9, [sp, #64]
	ldr x9, [sp, #32]
	ldr x10, [sp, #64]
	str x9, [x10]
	add x9, xzr, #56
	str x9, [sp, #72]
	ldr x9, [sp, #40]
	ldr x10, [sp, #72]
	str x9, [x10]
	add x19, xzr, #48
	add x20, xzr, #80
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #80
	add x20, xzr, #96
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #96
	add x20, xzr, #112
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x9, [sp, #128]
	ldr x9, [sp, #112]
	str x9, [sp, #128]
	ldr x9, [sp, #136]
	ldr x9, [sp, #120]
	str x9, [sp, #136]
	ldr x9, [sp, #144]
	ldr x10, [sp, #128]
	add x9, x10, #0
	str x9, [sp, #144]
	ldr x9, [sp, #152]
	ldr x10, [sp, #144]
	mov x9, x10
	str x9, [sp, #152]
	add x19, xzr, #96
	add x20, xzr, #160
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #96
	add x20, xzr, #176
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x0, [sp, #176]
	ldr x1, [sp, #184]
	bl . + 312
	str x0, [sp, #192]
	ldr x9, [sp, #200]
	ldr x10, [sp, #192]
	mov x9, x10
	str x9, [sp, #200]
	movz x0, #1
	ldr x9, [sp, #152]
	mov x1, x9
	ldr x9, [sp, #200]
	mov x2, x9
	bl . - 716
	str x0, [sp, #208]
	ldr x9, [sp, #208]
	str x9, [sp, #216]
	add x19, xzr, #96
	add x20, xzr, #224
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #96
	add x20, xzr, #240
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x0, [sp, #240]
	ldr x1, [sp, #248]
	bl . + 164
	str x0, [sp, #256]
	ldr x9, [sp, #264]
	ldr x10, [sp, #256]
	mov x9, x10
	str x9, [sp, #264]
	ldr x9, [sp, #272]
	ldr x9, [sp, #216]
	str x9, [sp, #272]
	ldr x9, [sp, #272]
	ldr x10, [sp, #264]
	cmp x9, x10
	b.ne _A1f.4main..L9
	ldrsb x9, [sp, #280]
	mov x9, xzr
	str xzr, [sp, #280]
	strb w9, [sp, #280]
	b _A1f.4main..L10
_A1f.4main..L9:
	nop
	movz x9, #1
	strb w9, [sp, #280]
_A1f.4main..L10:
	nop
	ldrsb x9, [sp, #280]
	cbnz x9, _A1f.4main..L6
	b _A1f.4main..L3
_A1f.4main..L3:
	b _A1f.4main..L5
_A1f.4main..L4:
	svc #0
_A1f.4main..L5:
	b _A1f.4main..L7
_A1f.4main..L6:
	movz x0, #1
	b _A1f.4main..L8
_A1f.4main..L7:
	movz x0, #0
	b _A1f.4main..L8
_A1f.4main..L8:
	nop
	ldr x30, [sp, #376]
	ldr x29, [sp, #368]
	ldr x19, [sp, #360]
	ldr x20, [sp, #352]
	ldr x23, [sp, #328]
	ldr x28, [sp, #288]
	add xzr, xzr, #384
	ret
	.size _A1f.4main, .-_A1f.4main
_A1m4core5slice.3lenvtt:
	sub xzr, xzr, #192
	str x30, [sp, #184]
	str x29, [sp, #176]
	str x19, [sp, #168]
	str x20, [sp, #160]
	str x23, [sp, #136]
	str x28, [sp, #96]
	add x29, xzr, #176
_A1m4core5slice.3lenvtt..L11:
	str x0, [sp]
	str x1, [sp, #8]
	add x19, xzr, #0
	add x20, xzr, #16
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #16
	add x20, xzr, #32
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #32
	add x20, xzr, #48
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	add x19, xzr, #48
	add x20, xzr, #64
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x23, [x19]
	str x23, [x20]
	add x19, x19, #8
	add x20, x20, #8
	ldr x9, [sp, #80]
	ldr x9, [sp, #64]
	str x9, [sp, #80]
	ldr x9, [sp, #88]
	ldr x9, [sp, #72]
	str x9, [sp, #88]
	ldr x9, [sp, #88]
	mov x0, x9
	b _A1m4core5slice.3lenvtt..L12
_A1m4core5slice.3lenvtt..L12:
	nop
	ldr x30, [sp, #184]
	ldr x29, [sp, #176]
	ldr x19, [sp, #168]
	ldr x20, [sp, #160]
	ldr x23, [sp, #136]
	ldr x28, [sp, #96]
	add xzr, xzr, #192
	ret
	.size _A1m4core5slice.3lenvtt, .-_A1m4core5slice.3lenvtt
_start:
	ldr x21, [sp]
	add x22, xzr, #8
	mov x29, xzr
	bl . - 1016
	movz x8, #93
	svc #0
	.size _start, .-_start
	.byte 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x66, 0x72, 0x6f, 0x6d, 0x20, 0x61, 0x61, 0x72, 0x63, 0x68
	.byte 0x36, 0x34, 0x20, 0x61, 0x73, 0x6d, 0x0a
