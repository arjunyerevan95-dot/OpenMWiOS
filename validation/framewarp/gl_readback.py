"""Run from a Windows graphics session. Offscreen GL 2.1+ compatibility test, no OpenMW data."""
import ctypes as c
from ctypes import wintypes as w
import pathlib
import re
import struct
import sys

if sys.platform != 'win32':
    raise SystemExit('This standalone WGL readback runs on Windows only')
root = pathlib.Path(__file__).resolve().parents[2]
source = (root / 'apps/openmw/mwrender/pingpongcanvas.cpp').read_text()
vertex, fragment = (s.encode() for s in re.findall(r'R"glsl\((.*?)\)glsl"', source, re.S))
user, gdi, gl = c.windll.user32, c.windll.gdi32, c.windll.opengl32
P, I, U, F, B = c.c_void_p, c.c_int, c.c_uint, c.c_float, c.c_char_p

def api(dll, name, result, *types):
    fn = getattr(dll, name)
    fn.argtypes, fn.restype = types, result
    return fn

# An unmapped device context, no visible window, messages or desktop input.
window = api(user, 'CreateWindowExW', P, U, w.LPCWSTR, w.LPCWSTR, U, I, I, I, I, P, P, P, P)(
    0, 'STATIC', 'OMW offscreen test', 0x80000000, 0, 0, 128, 128, None, None, None, None)
assert window, 'no offscreen window'
dc = api(user, 'GetDC', P, P)(window)
pfd = c.create_string_buffer(struct.pack('<HHIBB', 40, 1, 0x24, 0, 32) + bytes(30))
fmt = api(gdi, 'ChoosePixelFormat', I, P, P)(dc, pfd)
assert fmt and api(gdi, 'SetPixelFormat', I, P, I, P)(dc, fmt, pfd)
ctx = api(gl, 'wglCreateContext', P, P)(dc)
make = api(gl, 'wglMakeCurrent', I, P, P)
assert ctx and make(dc, ctx)
getproc = api(gl, 'wglGetProcAddress', P, B)
def ext(name, restype, *args):
    ptr = getproc(name.encode())
    assert ptr and ptr > 3, name
    return c.WINFUNCTYPE(restype, *args)(ptr)
try:
    get = api(gl, 'glGetString', B, U)
    print('GL', get(0x1F02).decode(), get(0x1F01).decode())
    program = ext('glCreateProgram', U)()
    for kind, code in [(0x8B31, vertex), (0x8B30, fragment)]:
        shader = ext('glCreateShader', U, U)(kind)
        ext('glShaderSource', None, U, I, P, P)(shader, 1, c.byref(B(code)), None)
        ext('glCompileShader', None, U)(shader)
        ok, err = I(), c.create_string_buffer(2048)
        ext('glGetShaderiv', None, U, U, P)(shader, 0x8B81, c.byref(ok))
        ext('glGetShaderInfoLog', None, U, I, P, P)(shader, 2048, None, err)
        assert ok.value, err.value
        ext('glAttachShader', None, U, U)(program, shader)
    ext('glLinkProgram', None, U)(program)
    ext('glGetProgramiv', None, U, U, P)(program, 0x8B82, c.byref(ok))
    assert ok.value
    ext('glUseProgram', None, U)(program)
    uniform = ext('glGetUniformLocation', I, U, B)
    def loc(name):
        idx = uniform(program, name.encode())
        assert idx >= 0, name
        return idx
    def flag(name, value):
        ext('glUniform1i', None, I, I)(loc(name), value)
    def vec(name, x, y, z):
        ext('glUniform3f', None, I, F, F, F)(loc(name), x, y, z)
    # 100x100 visible, four additional pixels on each side.
    for unit in range(2):
        data = bytearray()
        for row in range(108):
            for col in range(108):
                rgba = (2*col, 2*row, 0, 255) if unit == 0 else (
                    (0, 0, 255, 255) if 44 <= col < 62 and row < 20 else (0, 0, 0, 0))
                data.extend(rgba)
        ext('glActiveTexture', None, U)(0x84C0 + unit)
        gl.glBindTexture(0x0DE1, 1 + unit)
        for param in (0x2800, 0x2801):
            gl.glTexParameteri(0x0DE1, param, 0x2601)
        api(gl, 'glTexImage2D', None, U, I, I, I, I, I, U, U, P)(
            0x0DE1, 0, 0x8058, 108, 108, 0, 0x1908, 0x1401, bytes(data))
    gl.glViewport(0, 0, 100, 100)
    fence = ext('glFenceSync', P, U, U)
    poll = ext('glClientWaitSync', U, P, U, c.c_uint64)
    dispose = ext('glDeleteSync', None, P)
    flag('sceneImage', 0)
    flag('foregroundImage', 1)
    ext('glUniform2f', None, I, F, F)(loc('crop'), 100/108, 100/108)
    vec('axisX', 100/108, 0, 0)
    vec('axisY', 0, 100/108, 0)
    def draw(offset, hands):
        vec('centre', offset * 2/108, 0, 1)
        flag('showForeground', hands)
        gl.glBegin(4)
        for x, y in ((-1,-1),(-1,3),(3,-1)):
            gl.glVertex2i(x, y)
        gl.glEnd()
        reader = fence(0x9117, 0)
        assert reader
        gl.glFlush()
        assert poll(reader, 0, 0) in (0x911A, 0x911B, 0x911C)
        image = (c.c_ubyte * 40000)()
        api(gl, 'glReadPixels', None, I, I, I, I, U, U, P)(0,0,100,100,0x1908,0x1401,image)
        assert poll(reader, 0, 0) in (0x911A, 0x911C)
        dispose(reader)
        assert gl.glGetError() == 0
        return bytes(image)
    for dx, hands in [(0,0), (0,1), (2,1), (-2,1)]:
        output = draw(dx, hands)
        for y in range(100):
            for x in range(100):
                rgb = output[(100*y+x)*4:(100*y+x)*4+3]
                expected = (0,0,255) if hands and 40 <= x < 58 and y < 16 else (2*(x+4+dx), 2*(y+4), 0)
                assert max(abs(a-b) for a,b in zip(rgb,expected)) <= 1, (x,y,rgb,expected)
    print('PASS production GLSL compile/link and 40000 pixels: centre crop, left/right movement, stable foreground')
    print('PASS four GL reader fences polled with zero timeout and retired after host readback')
finally:
    make(None, None)
    api(gl, 'wglDeleteContext', I, P)(ctx)
    api(user, 'ReleaseDC', I, P, P)(window, dc)
    api(user, 'DestroyWindow', I, P)(window)
