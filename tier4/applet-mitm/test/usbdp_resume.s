.text
.org 0x51858
b.eq recheck
cleanup:
.org 0x51880
dispatch:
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

// HOS event 3, prior request active, attached DFP. Native cleanup
// before sink dispatch only when a published source changed to sink.
.org 0x68dec
recheck:
ldr w9,[x19,#0x38]
tst w9,#1
b.eq dispatch
tst w9,#0x10
b.eq dispatch
ldrh w9,[x19,#0x1212]
tst w9,#0x2000
b.ne dispatch
ldrh w9,[x19,#0x1210]
mov w10,#0xf7fb
and w9,w9,w10
mov w10,#0x4680
cmp w9,w10
b.eq cleanup
b dispatch
