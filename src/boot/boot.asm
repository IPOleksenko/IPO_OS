%include "config.inc"

BITS 16
ORG 0x7C00

start_entry:
    jmp short start
banner: db "IPO_OS by IPOleksenko", 13, 10, 0
disk_error:
    xor bx, bx
    mov ax, 0x0E45
    int 0x10
halt:
    hlt
    jmp halt

start:
    cli
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov bp, dx                      ; preserve BOOT_DRIVE in BP (low byte)
    xchg bx, ax                     ; BX = 0 for INT 10h

    mov si, banner
    mov ah, 0x0E
.ploop:
    lodsb
    test al, al
    jz .pdone
    int 0x10
    jmp .ploop
.pdone:

    ; Require INT 13h LBA extensions
    mov ah, 0x41
    mov bx, 0x55AA
    int 0x13
    jc disk_error
    cmp bx, 0xAA55
    jne disk_error

    ; Enable A20: BIOS INT 15h AX=2401h, fallback to Fast A20 port 0x92
    mov ax, 0x2401
    int 0x15
    jnc .a20_done
    in al, 0x92
    cmp al, 0xFF
    je disk_error
    and al, 0xFE
    or al, 0x02
    out 0x92, al
.a20_done:

    ; Load kernel from LBA KERNEL_START_LBA in <=64-sector chunks via 0x10000 -> 1 MiB
    mov si, dap
    mov cx, KERNEL_SECTORS
    mov edi, 0x00100000
.read_loop:
    mov ax, 64
    cmp cx, ax
    jae .do_read
    mov ax, cx
.do_read:
    mov [si+2], ax
    pushad
    mov dx, bp
    mov ah, 0x42
    int 0x13
    jc disk_error
    popad

    mov bx, [si+2]
    test bx, bx
    jz disk_error

    ; Re-enter Unreal Mode after INT 13h (BIOS/SMM may reset DS/ES limits)
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    inc ax
    mov cr0, eax
    jmp short .eu1
.eu1:
    push byte 0x10
    pop ds
    push ds
    pop es
    dec ax
    mov cr0, eax
    jmp short .eu2
.eu2:
    push ss
    pop ds
    push ss
    pop es
    cld

    push cx
    movzx ecx, bx
    add [si+8], ecx
    adc [si+12], bh                 ; BH == 0 since BX <= 64
    shl ecx, 7
    push si
    mov esi, 0x00010000
    a32 rep movsd
    pop si
    pop cx
    sub cx, bx
    ja .read_loop

    ; Build E820 map at 0x6000; header (magic, count, ptr, sum=0) at 0x8FE0..0x8FF7
    xor ebx, ebx
    mov di, 0x8FE0
    mov si, di
    mov eax, 0x45383230             ; 'E820' magic
    stosd
    xor eax, eax
    mov cx, 5
    rep stosd
    mov byte [si+9], 0x60           ; ptr low = 0x6000
    push 0x0600
    pop es
    xor di, di

.detect_loop:
    cmp di, 0x17E0                  ; keep 0x6000+di < 0x7800 (below stack at 0x7C00)
    jae .detect_done
    mov eax, 0xE820
    push dword 24
    pop ecx
    mov edx, 0x534D4150
    mov byte [es:di+20], 1
    int 0x15
    jc .detect_done
    cmp eax, edx
    jne .detect_done
    cmp cl, 20
    jb .skip_entry
    test byte [es:di+20], 1
    jz .skip_entry
    mov eax, [es:di+8]
    or eax, [es:di+12]
    jz .skip_entry
    inc dword [si+4]
    add di, 20
.skip_entry:
    test ebx, ebx
    jnz .detect_loop

.detect_done:
    test di, di
    jnz .detect_exit
    mov ax, 0xE801
    int 0x15
    jc .detect_exit
    mov di, ax
    or di, bx
    jnz .have_e801
    xchg ax, cx
    mov bx, dx
.have_e801:
    add ax, 1024                    ; include base 1 MiB (in KiB)
    movzx eax, ax
    shl eax, 10
    mov [si+16], eax
    add [si+18], bx
    adc byte [si+20], 0

.detect_exit:
    cli
    mov eax, cr0
    inc ax
    mov cr0, eax
    jmp 0x08:pmode_entry

gdt_start:
gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start
    dw 0
    dq 0x00CF9A000000FFFF           ; 0x08: code
    dq 0x00CF92000000FFFF           ; 0x10: data
gdt_end:

[BITS 32]
pmode_entry:
    push byte 0x10
    pop eax
    mov ds, ax
    mov es, ax
    mov ss, ax
    movzx esp, sp
    cld
    mov esi, 0x00100002
    mov edi, banner
    cmpsd
    jne .pm_halt
    jmp 0x00100000
.pm_halt:
    hlt
    jmp .pm_halt

[BITS 16]
dap:
    db 16, 0
    dw 0
    dw 0x0000
    dw 0x1000
    dd KERNEL_START_LBA, 0

times 446-($-$$) db 0

; Protective MBR skeleton (sector count and GPT at LBA 1..33 populated dynamically at boot)
db 0x00
db 0x00, 0x02, 0x00
db 0xEE
db 0xFF, 0xFF, 0xFF
dd 1
dd 0

times 48 db 0

dw 0xAA55
