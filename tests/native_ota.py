"""Thumb fixture for Native ABI 2 handoffs."""

TEXT = 0x03038000
# mov r4,r0 ; ldr r3,[r4,#32] ; movs r0,#0 ; blx r3 (automatic startup)
# movs r1,#90 ; str r1,[r4,#40] ; b . ; nop
CODE = bytes.fromhex("0446236a002098475a21a162fee700bf")
