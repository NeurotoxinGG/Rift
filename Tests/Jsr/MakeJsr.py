import struct, sys

def u1(v): return struct.pack('>B', v)
def u2(v): return struct.pack('>H', v)
def u4(v): return struct.pack('>I', v)

pool = []
def utf8(s):
    pool.append(b'\x01' + u2(len(s)) + s.encode()); return len(pool)
def cls(name):
    i = utf8(name); pool.append(b'\x07' + u2(i)); return len(pool)

this = cls('Jsr'); sup = cls('java/lang/Object')
code_name = utf8('Code'); exc = cls('java/lang/Exception')

def method(name, desc, bc, max_stack, max_locals, handlers=()):
    body = u2(max_stack) + u2(max_locals) + u4(len(bc)) + bc + u2(len(handlers))
    for (s, e, h, t) in handlers:
        body += u2(s) + u2(e) + u2(h) + u2(t)
    body += u2(0)
    return u2(0x0009) + u2(utf8(name)) + u2(utf8(desc)) + u2(1) + u2(code_name) + u4(len(body)) + body

# static int twice(int x): two calls to a subroutine that increments x.
twice = bytes([
    0xa8, 0x00, 0x08,        # 0: jsr 8
    0xa8, 0x00, 0x05,        # 3: jsr 8
    0x1a,                    # 6: iload_0
    0xac,                    # 7: ireturn
    0x4c,                    # 8: astore_1
    0x84, 0x00, 0x01,        # 9: iinc 0 1
    0xa9, 0x01,              # 12: ret 1
])

# static int fin(int x): try { x = 10 / x; } finally { x += 1 } return x  (old javac shape)
fin = bytes([
    0x10, 0x0a,              # 0: bipush 10
    0x1a,                    # 2: iload_0
    0x6c,                    # 3: idiv
    0x3b,                    # 4: istore_0
    0xa8, 0x00, 0x0c,        # 5: jsr 17
    0xa7, 0x00, 0x10,        # 8: goto 24
    0x4d,                    # 11: astore_2
    0xa8, 0x00, 0x05,        # 12: jsr 17
    0x2c,                    # 15: aload_2
    0xbf,                    # 16: athrow
    0x4e,                    # 17: astore_3
    0x84, 0x00, 0x01,        # 18: iinc 0 1
    0xa9, 0x03,              # 21: ret 3
    0x00,                    # 23: nop
    0x1a,                    # 24: iload_0
    0xac,                    # 25: ireturn
])

methods = [method('twice', '(I)I', twice, 1, 2), method('fin', '(I)I', fin, 2, 4, [(0, 5, 11, 0)])]
out = u4(0xcafebabe) + u2(0) + u2(49) + u2(len(pool) + 1) + b''.join(pool)
out += u2(0x0021) + u2(this) + u2(sup) + u2(0) + u2(0) + u2(len(methods)) + b''.join(methods) + u2(0)
open(sys.argv[1], 'wb').write(out)
