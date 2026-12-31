.text
.org 0x51890
sink:
.org 0x5194c
stop:
.org 0x5196c
b check
source:
.org 0x68da4
check:
tbz w0,#0,failed
b source
failed:
mov w9,#0x1250
ldrb w9,[x19,x9]
cbnz w9,skip
ldrh w8,[x19,#0x1210]
mov w9,#0xf4fb
and w9,w8,w9
mov w10,#0x4480
cmp w9,w10
b.ne skip
ubfx w9,w8,#8,#2
sub w9,w9,#1
cmp w9,#1
b.hi skip
mov x0,x19
b sink
skip:
b stop
