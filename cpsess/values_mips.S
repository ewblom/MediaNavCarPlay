# The part of the video decoder that reads bits, for the processor of the unit. h264.c has the same in C, for other processors: see there for
# what it does. Here everything stays in registers, and the slots after loads and jumps are used.
#
# In all of it: $4 the Reader (at 0, end 4, value 8, range 12, count 16, last 20, to 24, and behind it the contexts), $8 value, $9 range, $10 count,
# $1 the answer: 0 or 32. $11 to $15 are free, but refill keeps $11.

        .section .text.h264_yes, "ax", @progbits
        .set    noreorder
        .set    noat
        .set    nomacro

# One yes or no, with the context at offset(context)
        .macro  YES context, offset
        lw      $12, \offset(\context)
        srl     $14, $9, 27
        andi    $14, $14, 12
        addu    $14, $14, $12
        lw      $14, 0($14)
        andi    $1, $12, 32
        subu    $9, $9, $14
        sltu    $15, $8, $9
        beqz    $15, 1f
        lw      $13, 16($12)
        bltz    $9, 3f
        sw      $13, \offset(\context)
        addiu   $10, $10, -1
        sll     $9, $9, 1
        bgtz    $10, 3f
        sll     $8, $8, 1
        b       2f
        nop
1:      lw      $13, 20($12)
        subu    $8, $8, $9
        clz     $15, $14
        sw      $13, \offset(\context)
        sllv    $8, $8, $15
        sllv    $9, $14, $15
        subu    $10, $10, $15
        bgtz    $10, 3f
        xori    $1, $1, 32
2:      bal     refill
        nop
3:
        .endm

# Two more bytes. The usual case is here, h264_two_bytes does the others
        .p2align 5
        .ent    refill
refill:
        lw      $12, 0($4)
        lw      $13, 4($4)
        addiu   $14, $12, 2
        sltu    $13, $13, $14
        bnez    $13, refill_rare
        lbu     $13, 0($12)
        lbu     $12, 1($12)
        addiu   $15, $0, 3
        beq     $13, $15, refill_rare
        sll     $13, $13, 8
        beq     $12, $15, refill_rare
        or      $12, $12, $13
        sw      $14, 0($4)
        addiu   $13, $0, 7
        subu    $13, $13, $10
        sllv    $12, $12, $13
        or      $8, $8, $12
        jr      $ra
        addiu   $10, $10, 16
refill_rare:
        addiu   $sp, $sp, -72
        sw      $1, 16($sp)
        sw      $2, 20($sp)
        sw      $3, 24($sp)
        sw      $4, 28($sp)
        sw      $5, 32($sp)
        sw      $6, 36($sp)
        sw      $7, 40($sp)
        sw      $8, 44($sp)
        sw      $9, 48($sp)
        sw      $10, 52($sp)
        sw      $11, 56($sp)
        sw      $24, 60($sp)
        sw      $ra, 68($sp)
        jal     h264_two_bytes
        sw      $25, 64($sp)
        lw      $10, 52($sp)
        lw      $8, 44($sp)
        addiu   $13, $0, 7
        subu    $13, $13, $10
        sllv    $12, $2, $13
        or      $8, $8, $12
        addiu   $10, $10, 16
        lw      $1, 16($sp)
        lw      $2, 20($sp)
        lw      $3, 24($sp)
        lw      $4, 28($sp)
        lw      $5, 32($sp)
        lw      $6, 36($sp)
        lw      $7, 40($sp)
        lw      $9, 48($sp)
        lw      $11, 56($sp)
        lw      $24, 60($sp)
        lw      $25, 64($sp)
        lw      $ra, 68($sp)
        jr      $ra
        addiu   $sp, $sp, 72
        .end    refill

# u32 h264_yes(Reader *r, u32 bytes)
        .p2align 5
        .globl  h264_yes
        .ent    h264_yes
h264_yes:
        addu    $5, $4, $5
        lw      $12, 28($5)
        lw      $9, 12($4)
        lw      $8, 8($4)
        srl     $14, $9, 27
        andi    $14, $14, 12
        addu    $14, $14, $12
        lw      $14, 0($14)
        srl     $2, $12, 5
        subu    $9, $9, $14
        sltu    $15, $8, $9
        beqz    $15, 1f
        andi    $2, $2, 1
        lw      $13, 16($12)
        bltz    $9, 3f
        sw      $13, 28($5)
        lw      $10, 16($4)
        sll     $8, $8, 1
        sll     $9, $9, 1
        addiu   $10, $10, -1
        b       2f
        sw      $8, 8($4)
1:      lw      $13, 20($12)
        subu    $8, $8, $9
        clz     $15, $14
        sw      $13, 28($5)
        lw      $10, 16($4)
        sllv    $8, $8, $15
        sllv    $9, $14, $15
        subu    $10, $10, $15
        xori    $2, $2, 1
        sw      $8, 8($4)
2:      sw      $9, 12($4)
        bgtz    $10, 4f
        sw      $10, 16($4)
        j       h264_refilled
        move    $5, $2
3:      jr      $ra
        sw      $9, 12($4)
4:      jr      $ra
        nop
        .end    h264_yes

# The stack of the next two: from 24 what they save, from 40 a list with the places that have a value
        .macro  START
        addiu   $sp, $sp, -104
        sw      $ra, 36($sp)
        lw      $8, 8($4)
        lw      $9, 12($4)
        lw      $10, 16($4)
        addiu   $2, $sp, 40
        .endm

# u32 h264_values_4(Reader *r, u8 *used, u32 most, u8 *size, u8 *largest, const u32 *scale, u8 *any)
        .p2align 5
        .globl  h264_values_4
        .ent    h264_values_4
h264_values_4:
        START
        lw      $24, 128($sp)
        move    $3, $0
        YES     $24, 0
        beqz    $1, levels_none
        sll     $6, $6, 2
        addu    $6, $5, $6
places_4_next:
        YES     $5, 0
        beqz    $1, places_4_no
        addiu   $5, $5, 4
        sb      $3, 0($2)
        YES     $5, 240
        bnez    $1, levels
        addiu   $2, $2, 1
places_4_no:
        bne     $5, $6, places_4_next
        addiu   $3, $3, 1
        sb      $3, 0($2)
        b       levels
        addiu   $2, $2, 1
        .end    h264_values_4

# void h264_values_8(Reader *r, u8 *used, const u8 (*contexts)[2], u8 *size, u8 *largest, const u32 *scale)
        .p2align 5
        .globl  h264_values_8
        .ent    h264_values_8
h264_values_8:
        START
        move    $3, $0
        addiu   $11, $6, 126
places_8_next:
        lbu     $24, 0($6)
        addiu   $6, $6, 2
        addu    $24, $5, $24
        YES     $24, 0
        beqz    $1, places_8_no
        lbu     $24, -1($6)
        sb      $3, 0($2)
        addu    $24, $5, $24
        YES     $24, 0
        bnez    $1, levels
        addiu   $2, $2, 1
places_8_no:
        bne     $6, $11, places_8_next
        addiu   $3, $3, 1
        sb      $3, 0($2)
        addiu   $2, $2, 1

# Both go on here. $5 the first place, $6 behind the last, $2 to, $3 the context for one, $24 the context for larger,
# $25 the last of those, $16 the level, $17 the scale, $18 the scales
levels:
        sw      $3, 20($4)
        addiu   $5, $sp, 40
        move    $6, $2
        lw      $2, 24($4)
        sw      $18, 32($sp)
        lw      $25, 120($sp)
        lw      $18, 124($sp)
        sw      $16, 24($sp)
        sw      $17, 28($sp)
        addiu   $3, $7, 4
        addiu   $24, $7, 20
levels_next:
        addiu   $6, $6, -1
        lbu     $12, 0($6)
        sll     $12, $12, 2
        addu    $12, $18, $12
        lw      $17, 0($12)
        YES     $3, 0
        bnez    $1, levels_large
        move    $16, $17
        beq     $3, $7, levels_sign
        subu    $12, $3, $7
        sltiu   $12, $12, 16
        sll     $12, $12, 2
        addu    $3, $3, $12
levels_sign:
        srl     $12, $9, 1
        sltu    $13, $8, $12
        bnez    $13, 1f
        addiu   $10, $10, -1
        subu    $8, $8, $12
        andi    $14, $17, 255
        sll     $14, $14, 1
        subu    $16, $14, $16
1:      bgtz    $10, 2f
        sll     $8, $8, 1
        bal     refill
        nop
2:      sw      $16, 0($2)
        bne     $6, $5, levels_next
        addiu   $2, $2, 4
        ori     $16, $16, 1
        sw      $16, -4($2)
        lw      $16, 24($sp)
        lw      $17, 28($sp)
        lw      $18, 32($sp)
        sw      $2, 24($4)
        sw      $8, 8($4)
        sw      $9, 12($4)
        lw      $ra, 36($sp)
        sw      $10, 16($4)
        addiu   $2, $0, 1
        jr      $ra
        addiu   $sp, $sp, 104
levels_none:
        sw      $8, 8($4)
        sw      $9, 12($4)
        lw      $ra, 36($sp)
        sw      $10, 16($4)
        move    $2, $0
        jr      $ra
        addiu   $sp, $sp, 104
levels_large:
        addiu   $16, $0, 2
levels_larger:
        YES     $24, 0
        beqz    $1, levels_times
        addiu   $12, $0, 14
        bne     $16, $12, levels_larger
        addiu   $16, $16, 1
        # more than 14: the rest is written in another way
        sw      $8, 8($4)
        sw      $9, 12($4)
        sw      $10, 16($4)
        addiu   $sp, $sp, -56
        sw      $2, 16($sp)
        sw      $4, 24($sp)
        sw      $5, 28($sp)
        sw      $6, 32($sp)
        sw      $7, 36($sp)
        sw      $24, 44($sp)
        jal     h264_rest
        sw      $25, 48($sp)
        addu    $16, $16, $2
        lw      $2, 16($sp)
        lw      $4, 24($sp)
        lw      $5, 28($sp)
        lw      $6, 32($sp)
        lw      $7, 36($sp)
        lw      $24, 44($sp)
        lw      $25, 48($sp)
        addiu   $sp, $sp, 56
        lw      $8, 8($4)
        lw      $9, 12($4)
        lw      $10, 16($4)
levels_times:
        andi    $12, $17, 255
        subu    $13, $17, $12
        mul     $16, $16, $13
        move    $3, $7
        sltu    $13, $24, $25
        sll     $13, $13, 2
        addu    $24, $24, $13
        b       levels_sign
        addu    $16, $16, $12
        .end    h264_values_8
