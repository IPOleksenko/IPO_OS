%include "config.inc"

BITS 16
ORG 0x7C00

start_entry:
    jmp short start
banner: db "IPO_OS by IPOleksenko", 13, 10, 0
disk_error:
    mov ax, 0x0E45
    int 0x10
halt:
    hlt
    jmp halt

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00

    mov bp, dx                      ; preserve BOOT_DRIVE in BP (low byte)

    mov si, banner
    mov ah, 0x0E
.ploop:
    lodsb
    test al, al
    jz .pdone
    int 0x10
    jmp .ploop
.pdone:

    ; Probe >=286/32-bit EFLAGS (NT bit 14) before executing 32-bit ops
    pushf
    pop ax
    mov cx, ax
    xor ah, 0x40
    push ax
    popf
    pushf
    pop ax
    xor ax, cx
    jz disk_error

    ; Require INT 13h LBA extensions
    mov ah, 0x41
    mov bx, 0x55AA
    int 0x13
    jc disk_error
    cmp bx, 0xAA55
    jne disk_error

    ; Enable Fast A20 (port 0x92) without pulsing bit 0 system reset
    in al, 0x92
    cmp al, 0xFF
    je .a20_done
    and al, 0xFE
    or al, 00000010b
    out 0x92, al
.a20_done:

    ; Enter Unreal Mode temporarily to load 4 GiB limits into DS/ES
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    inc ax
    mov cr0, eax
    mov bx, 0x10
    mov ds, bx
    mov es, bx
    dec ax
    mov cr0, eax
    push ss
    pop ds
    push ss
    pop es
    sti
    cld

    ; Load kernel from LBA 34 in 64-sector chunks through 0x10000 bounce buffer -> 1 MiB
    mov cx, KERNEL_SECTORS
    mov edi, 0x00100000

.read_loop:
    mov si, dap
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
    push cx
    movzx ecx, word [si+2]
    add [si+8], ecx
    shl ecx, 7
    mov esi, 0x00010000
    a32 rep movsd

    pop cx
    sub cx, 64
    ja .read_loop

    ; Build E820 map at 0x6000; store header (magic, count, ptr, 64-bit sum) at 0x8FE0..0x8FF7
    xor ebx, ebx
    mov di, 0x8FE0
    mov si, di
    mov eax, 0x45383230             ; 'E820' magic
    stosd                           ; [0x8FE0]
    xor eax, eax
    mov cx, 5
    rep stosd                       ; [0x8FE4..0x8FF7] = 0 (leaves ECX = 0)
    mov byte [si+9], 0x60           ; ptr low = 0x6000
    push 0x0600
    pop es
    xor di, di

.detect_loop:
    ; Guard against overwriting stack/bootloader at 0x7C00 (0x6000 + di < 0x7800)
    cmp di, 0x17E0
    jae .detect_done
    mov eax, 0xE820
    push 24
    pop cx
    mov edx, 0x534D4150
    int 0x15
    jc .detect_done
    cmp eax, edx
    jne .detect_done
    cmp cl, 20
    jb .skip_entry
    cmp cl, 24
    jb .no_ext_attr
    test byte [es:di+20], 1
    jz .skip_entry
.no_ext_attr:
    inc dword [si+4]

    cmp dword [es:di+16], 1
    jne .next_entry

    mov eax, [es:di+8]
    mov edx, [es:di+12]
    add [si+16], eax
    adc [si+20], edx

.next_entry:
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
    test ax, ax
    jnz .have_e801
    xchg ax, cx
    mov bx, dx
.have_e801:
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
    dq 0x00CF9A000000FFFF   ; 0x08: code
    dq 0x00CF92000000FFFF   ; 0x10: data
gdt_end:

[BITS 32]
pmode_entry:
    push byte 0x10
    pop eax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esi, 0x00100002
    mov edi, banner
    cmpsd
    jne .pm_halt
    cmpsw
    jne .pm_halt
    jmp 0x00100000
.pm_halt:
    hlt
    jmp .pm_halt

[BITS 16]
dap:
    db 16
    db 0
dap_sectors:
    dw 0
    dw 0x0000
dap_seg:
    dw 0x1000
dap_lba:
    dd KERNEL_START_LBA
    dd 0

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
