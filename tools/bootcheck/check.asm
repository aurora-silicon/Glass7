; SPDX-License-Identifier: MIT
; Boot only the synthetic disk from image.py in the volatile lab.
; Reject other BIOSes, media and marker layouts before issuing INT 13h writes.
bits 16
org 0x7c00
%define EDGE (0x800000 - 1) ; last sector below 4 GiB
%define TAIL (24 * 2097152 - 1)
start:
    cli
    xor ax, ax
    mov ss, ax
    mov sp, 0x7c00
    mov ds, ax
    mov es, ax
    cld
    sti
    cmp dl, 0x80
    jne fail
    mov ax, 0xf000
    mov fs, ax
    cmp dword [fs:0xd080], 'GXP1'
    jne fail
    mov si, 0xd080
    mov cx, 8
    xor eax, eax
sum:
    add eax, [fs:si]
    add si, 4
    loop sum
    test eax, eax
    jnz fail
    mov dword [dap+8], TAIL
    mov word [dap+2], 1
    call read
    cmp dword [0x600], 'G7TL'
    jne fail
    mov dword [dap+8], EDGE
    mov word [dap+2], 2
    call read
    cmp dword [0x600], 'G7LO'
    jne fail
    cmp dword [0x800], 'G7HI'
    jne fail
    mov dword [0x600], 'LOW!'
    mov dword [0x800], 'HIGH'
    mov ax, 0x4300
    call disk
    mov dword [dap+8], TAIL
    mov word [dap+2], 1
    call read
    cmp dword [0x600], 'G7TL'
    jne fail
    mov dword [dap+8], EDGE - 1
    mov word [dap+2], 4
    call read
    cmp dword [0x600], 'G7L-'
    jne fail
    cmp dword [0x800], 'LOW!'
    jne fail
    cmp dword [0xa00], 'HIGH'
    jne fail
    cmp dword [0xc00], 'G7H+'
    jne fail
    mov si, ok
    jmp emit
read:
    mov ah, 0x42
disk:
    mov dl, 0x80
    mov si, dap
    int 0x13
    jc fail
    ret
fail:
    mov si, bad
emit:
    mov dx, 0x3f8
    lodsb
    test al, al
    jz halt
    out dx, al
    jmp emit
halt:
    sti
    hlt
    jmp halt
align 4
dap: db 16,0
    dw 1,0x600,0
    dq 0
ok: db '[G7LAB] GXP1 and 24 GiB COW PASS',13,10,'[G7LAB] END',13,10,0
bad: db '[G7LAB] FAIL',13,10,'[G7LAB] END',13,10,0
times 510-($-$$) db 0
dw 0xaa55
