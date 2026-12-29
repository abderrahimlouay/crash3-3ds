# Disassembles main program code: dis.py EXE START END (needs capstone)
import struct,sys
from capstone import *
b=open(sys.argv[1],'rb').read()[2048:]; s,e=int(sys.argv[2],16),int(sys.argv[3],16)
md=Cs(CS_ARCH_MIPS,CS_MODE_MIPS32|CS_MODE_LITTLE_ENDIAN); md.skipdata=True
for i in md.disasm(b[s-0x80010000:e-0x80010000],s): print('%x %s %s'%(i.address,i.mnemonic,i.op_str))
