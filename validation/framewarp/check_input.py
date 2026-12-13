"""Compile the exact non-consuming SDL method with a deterministic queue fixture."""
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

root = Path(__file__).resolve().parents[2]
code = (root / "components/sdlutil/sdlinputwrapper.cpp").read_text()
body = code[code.index("    bool InputWrapper::peekRelativeMotion"):code.index("    void InputWrapper::capture")]
assert "SDL_GETEVENT" not in body and "SDL_PumpEvents" not in body
fixture = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
using Sint32 = std::int32_t;
struct Motion { unsigned which=0, windowID=4, timestamp=990; int xrel=0, yrel=0; };
struct SDL_Event { Motion motion; };
static SDL_Event queue[33];
static int n=0;
constexpr int SDL_PEEKEVENT=2, SDL_MOUSEMOTION=3;
static unsigned SDL_GetWindowID(int w) {return static_cast<unsigned>(w);}
static unsigned SDL_GetTicks() {return 1000;}
static int SDL_PeepEvents(SDL_Event* events, int limit, int kind, int lo, int hi)
{
    assert(kind == SDL_PEEKEVENT && lo == SDL_MOUSEMOTION && hi == SDL_MOUSEMOTION);
    int count=std::min(limit,n);
    for(int i=0; i<count; ++i) events[i]=queue[i];
    return count;
}
struct InputWrapper
{
    bool mWindowHasFocus=true, mWarpCompensate=false, mFirstMouseMove=false;
    int mSDLWindow=4;
    float mScaleX=2.5f, mScaleY=2.f;
    bool peekRelativeMotion(float&, float&) const;
};
""" + body + r"""
int main()
{
    InputWrapper input;
    float x, y;
    assert(input.peekRelativeMotion(x,y) && x==0 && y==0);
    n=2;
    queue[0].motion.xrel=3; queue[0].motion.yrel=-1;
    queue[1].motion.xrel=-1; queue[1].motion.yrel=4;
    for (int i=0;i<5;++i)
        assert(input.peekRelativeMotion(x,y) && x==5 && y==6 && n==2);
    input.mFirstMouseMove=true;
    assert(input.peekRelativeMotion(x,y) && x==-2 && y==8 && input.mFirstMouseMove);
    input.mWindowHasFocus=false;
    assert(!input.peekRelativeMotion(x,y));
    input.mWindowHasFocus=true;
    input.mWarpCompensate=true;
    assert(!input.peekRelativeMotion(x,y));
    input.mWarpCompensate=false;
    queue[1].motion.which=1;
    assert(!input.peekRelativeMotion(x,y));
    queue[1].motion.which=0;
    queue[1].motion.windowID=9;
    assert(!input.peekRelativeMotion(x,y));
    queue[1].motion.windowID=4;
    queue[1].motion.timestamp=100;
    assert(!input.peekRelativeMotion(x,y));
    n=33;
    assert(!input.peekRelativeMotion(x,y));
    n=-1;
    assert(!input.peekRelativeMotion(x,y));
    std::puts("PASS production SDL peek: no drain, DPI/rounding, first event, focus, warp, device, window, stale, overflow and error");
}
"""
cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++") or shutil.which("cl")
with TemporaryDirectory() as tmp:
    directory = Path(tmp)
    cpp = directory / "peek.cpp"
    cpp.write_text(fixture)
    if Path(cxx).name.lower() in ("cl", "cl.exe"):
        args = [cxx, "/nologo", "/EHsc", "/std:c++17", "/W4", "/WX", "peek.cpp", "/Fepeek.exe"]
    else:
        args = [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "peek.cpp", "-o", "peek.exe"]
    subprocess.run(args, cwd=directory, check=True)
    subprocess.run([str(directory / "peek.exe")], cwd=directory, check=True)
