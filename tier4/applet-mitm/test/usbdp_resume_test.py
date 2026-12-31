"""Replay HOS 22 source attachment on Apple Silicon. Pass the original USB .text dump.
PTM requests, cleanup and I2C reads are simulated. No device access or power writes.
"""
from pathlib import Path
import hashlib
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "source"
DIGEST = "efab6285f89510e60ea4f113887258cd946d08d2717b1fed7a7ee0c22aeaf47f"

# Keep original PC distances between entry, source handler, stubs and recovery.
# Return 0 for normal exit, 1 for source success, 2 for entry to sink handler.
def gen(image,name):
 def raw(start,end):
  return ''.join('.long '+hex(x[0])+'\n' for x in struct.iter_unpack('<I',image[start:end]))
 return f'''
.p2align 2
.globl _{name}
_{name}:
stp x19,x30,[sp,#-16]!
mov x19,x0
mov w12,w1
mov w13,w2
{raw(0x51880,0x51890)}
cmp x0,x19
cset w0,eq
lsl w0,w0,#1
b {name}_finish
.space {0x5194c-0x51890-16}
mov w0,#0
b {name}_finish
.space {0x51968-0x5194c-8}
{raw(0x51968,0x51970)}
mov w0,#1
{name}_finish:
ldp x19,x30,[sp],#16
ret
.space {0x53720-0x51970-12}
{raw(0x53720,0x53810)}
mov w0,#1
ret
.space {0x53980-0x53810-8}
mov w8,#0x1250
strb w13,[x19,x8]
ret
.space {0x54aa0-0x53980-12}
cmp w3,#3
b.ne {name}_ok
strh w12,[x1]
{name}_ok:
mov w0,#0
ret
.space {0x68da4-0x54aa0-20}
{raw(0x68da4,0x68dec)}
'''

PATCHER = r"""
#include "applet_mitm_usbdp_patterns.hpp"
#include <cassert>
#include <fstream>
#include <vector>
#include <iterator>
using namespace ams::mitm::applet::usbdp;
int main(int argc,char **argv) {
    assert(argc==2);
    std::ifstream in(argv[1],std::ios::binary);
    std::vector<uint8_t> text{std::istreambuf_iterator<char>(in),{}};
    for (int i : {9,12}) {
        auto &r=kUsbRules[i];
        size_t offset=0;
        PatchData bytes{"0x"};
        assert(MatchRuleInBuffer(r,text.data(),text.size(),&offset,&bytes)==PatchResult::PatchedBySft);
        assert(offset==r.expected_text_offset);
        std::memcpy(text.data()+offset,bytes.data,bytes.size);
    }
    std::ofstream("after.bin",std::ios::binary).write((char*)text.data(),text.size());
}
"""
CASES = r"""
#include <cstdio>
#include <cassert>
#include <cstring>
extern "C" int before(void*,int,int),after(void*,int,int);
int main(){
for(int status=0;status<65536;status++)for(int pending=0;pending<2;pending++){
  unsigned char ctx[0x1260]{};
  auto simulate=[&](auto run){
    ctx[0x31]=1;ctx[0x1250]=1;
    unsigned value=0x20009680;memcpy(ctx+0x1210,&value,4);
    return run(ctx,status,pending);
  };
  int was=simulate(before),now=simulate(after);
  bool ready=(status&0xf4fb)==0x4480 && ((status>>8&3)==1 || (status>>8&3)==2);
  assert(was==((status&0x1400)==0x1400));
  assert(now==((ready&&!pending)?2:was));
}
puts("131072 HOS before/after paths passed (mock PTM and I2C)");
}
"""

def main():
    path = Path(sys.argv[1]).resolve()
    original = path.read_bytes()
    if hashlib.sha256(original).hexdigest() != DIGEST:
        raise ValueError("Expected original HOS 22.0.0 USB .text")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        def run(*args):
            subprocess.run(args, cwd=root, check=True)
        (root / "patch.cpp").write_text(PATCHER)
        run("clang++", "-std=c++20", "-I", SOURCE, "patch.cpp", "-o", "patch")
        run("./patch", path)
        patched = (root / "after.bin").read_bytes()
        (root / "compare.s").write_text(".text\n" + gen(original, "before") + gen(patched, "after"))
        (root / "compare.cpp").write_text(CASES)
        run("clang++", "-std=c++20", "compare.cpp", "compare.s", "-o", "compare")
        run("./compare")

if __name__ == "__main__":
    main()
