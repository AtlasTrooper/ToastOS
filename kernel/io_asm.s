.global outb
.global inb
.global inl
.global outl

# outb(uint16_t port, uint8_t data)
# port -> di, data -> sil
outb:
    mov %di, %dx
    mov %sil, %al
    out %al, %dx
    ret

# uint8_t inb(uint16_t port)
# port -> di, return value in al
inb:
    mov %di, %dx
    in %dx, %al
    ret

#long versions
outl:
    movl %edi, %edx
    movl %esi, %eax
    outl %eax, %edx
    ret

inl:
    movl %edi, %edx
    in %edx, %eax
    ret