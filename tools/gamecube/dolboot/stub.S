/* Copied to high memory and run there, as the sections it copies overwrite
 * the loader. r3: {dst, src, len} jobs, r4: job count, r5: entry point.
 * Uses no stack and no absolute addresses. */

    .section .text.netboot_stub, "ax"
    .globl netboot_stub
    .globl netboot_stub_end

netboot_stub:
    mr      9, 3
1:  cmpwi   4, 0
    beq     5f
    lwz     6, 0(9)
    lwz     7, 4(9)
    lwz     8, 8(9)
    addi    9, 9, 12

    /* Copy */
    mr      10, 6
    mr      11, 8
2:  cmpwi   11, 0
    beq     3f
    lbz     0, 0(7)
    stb     0, 0(10)
    addi    7, 7, 1
    addi    10, 10, 1
    addi    11, 11, -1
    b       2b

    /* Out of the data cache, and stale code out of the instruction cache */
3:  rlwinm  10, 6, 0, 0, 26
    add     11, 6, 8
4:  cmplw   10, 11
    bge     6f
    dcbst   0, 10
    sync
    icbi    0, 10
    addi    10, 10, 32
    b       4b
6:  addi    4, 4, -1
    b       1b

5:  sync
    isync
    mtctr   5
    bctr

netboot_stub_end:
