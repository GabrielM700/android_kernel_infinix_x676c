#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The phone sleeps although something left the proximity sensor on, see prox/prox.c.

	patch_prox.py <audio.primary.mt6781.so> <out>

Puts prox.c into the room left at the end of the HAL's code page and leads two calls
through it: the one for a request about the ultrasound, and the one for "screen_state".
Needs clang, ld.lld and llvm-objcopy. Works on one build of the HAL only.
"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

HAL = 'ee627ed96d559657a064dc8edb1807a5'
TEXT, TEXT_END = 0x3b8940, 0x3b9000	# room in the file and in memory
BSS, BSS_END = 0x3d6100, 0x3d7000	# room in the last page of the HAL's own bss
SYMBOLS = {				# PLT entries
	'__android_log_print': 0x3af740,
	'usleep': 0x3afa40,
	'pthread_create': 0x3b0b50,
	'pthread_detach': 0x3b3a80,
	'pthread_mutex_lock': 0x3b1020,
	'pthread_mutex_unlock': 0x3b1040,
	'handle_request': 0x3b2c40,
	'stream_manager': 0x3b0260,
	'get_mode': 0x3b2eb0,
	'set_screen_state': 0x3b5c10,
}
CALLS = {				# address of the call: what it called, what it calls
	0x28dbf8: ('handle_request', 'prox_request'),
	0x2918cc: ('set_screen_state', 'prox_screen'),
}


def bl(at, to):
	return struct.pack('<I', 0x94000000 | ((to - at) >> 2) & 0x3ffffff)


def build(tmp):
	"""-> code, size of the data, address of each function"""
	src = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'prox', 'prox.c')
	obj, elf, out = (os.path.join(tmp, n) for n in ('prox.o', 'prox.elf', 'prox.bin'))
	lds = os.path.join(tmp, 'prox.lds')
	with open(lds, 'w') as f:
		f.write('SECTIONS { . = %#x; .text : { *(.text*) *(.rodata*) } . = %#x; '
			'.bss : { *(.bss*) } /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) '
			'*(.llvm*) } }\n' % (TEXT, BSS))
	subprocess.run(['clang', '--target=aarch64-linux-gnu', '-Os', '-ffreestanding', '-fPIC',
			'-fvisibility=hidden', '-fno-stack-protector', '-mgeneral-regs-only',
			'-fno-asynchronous-unwind-tables', '-Wall', '-Werror', '-c', src, '-o', obj],
		       check=True)
	subprocess.run(['ld.lld', '-T', lds, '-e', 'prox_request', obj, '-o', elf] +
		       ['--defsym=%s=%#x' % s for s in SYMBOLS.items()], check=True)
	subprocess.run(['llvm-objcopy', '-O', 'binary', '-j', '.text', elf, out], check=True)
	names = {}
	for line in subprocess.run(['llvm-nm', '-S', elf], check=True, capture_output=True,
				   text=True).stdout.splitlines():
		f = line.split()
		names[f[-1]] = int(f[0], 16)
		if f[-1] == 's':
			bss = int(f[0], 16) + int(f[1], 16)
	with open(out, 'rb') as f:
		return f.read(), bss, names


def patch(d):
	if hashlib.md5(d).hexdigest() != HAL:
		sys.exit('another build of the HAL')
	d = bytearray(d)
	with tempfile.TemporaryDirectory() as tmp:
		code, bss, names = build(tmp)
	assert TEXT + len(code) <= TEXT_END and bss <= BSS_END
	assert not any(d[TEXT:TEXT_END])
	d[TEXT:TEXT + len(code)] = code
	for at, (old, new) in CALLS.items():
		assert d[at:at + 4] == bl(at, SYMBOLS[old]), hex(at)
		d[at:at + 4] = bl(at, names[new])
	# the two segments grow into the room that their last pages have
	phoff, = struct.unpack_from('<Q', d, 32)
	size, n = struct.unpack_from('<HH', d, 54)
	done = 0
	for i in range(n):
		p = phoff + i * size
		kind, flags, off, va, pa, filesz, memsz, align = struct.unpack_from('<IIQQQQQQ', d, p)
		if kind != 1:
			continue
		if va <= TEXT - 1 < va + memsz + 0x1000 and flags & 1:
			assert off == va and filesz == memsz and va + filesz <= TEXT
			struct.pack_into('<QQ', d, p + 32, TEXT + len(code) - va, TEXT + len(code) - va)
			done += 1
		elif flags & 2 and va < BSS <= va + memsz + 0xfff:
			assert va + memsz <= BSS
			struct.pack_into('<Q', d, p + 40, bss - va)
			done += 1
	assert done == 2, done
	return bytes(d), len(code), names


if __name__ == '__main__':
	with open(sys.argv[1], 'rb') as f:
		new, size, names = patch(f.read())
	with open(sys.argv[2], 'wb') as f:
		f.write(new)
	print('%d bytes of code; request at %#x, screen at %#x' %
	      (size, names['prox_request'], names['prox_screen']))
