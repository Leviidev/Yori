import subprocess,re,sys
out=subprocess.check_output(["otool","-t","-X",sys.argv[1]]).decode()
words=[]
for line in out.splitlines():
    parts=line.split()[1:]
    words+=[ "0x"+p for p in parts]
# otool prints 32-bit words in little-endian-aware hex for arm64 objects
print("// generated from guest.s by gen_guest_h.py; do not edit")
print("#pragma once\n#include <cstdint>")
print("static const uint32_t kGuestCode[] = {"+", ".join(words)+"};")
