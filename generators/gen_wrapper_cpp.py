"""
Generates a plain C++ proxy DLL (wrapper32.cpp + wrapper32.def) with the exact same
forwarding logic and debug tracing as gen_wrapper.py's tslang wrapper.ts, but compilable
with the plain MSVC x86 toolchain - no tslang/LLVM involved. This exists to prove out a
32-bit build quickly: the tslang toolchain only has x64 runtime libraries installed right
now (see docs note in wrapper.ts), so a genuinely 32-bit wrapper.ts build needs an x86
LLVM/MLIR rebuild first. This script sidesteps that for a fast proof-of-concept.

Deliberately avoids #include <windows.h> (and therefore <wingdi.h>): that header declares
wgl*/Gl* prototypes unconditionally (NOGDI does not gate them), which would collide with
our own dllexport definitions of the same names. Instead it forward-declares only the
handful of kernel32 entry points actually used, exactly as wrapper.ts's `declare function`
lines do for the tslang build.

Usage: python gen_wrapper_cpp.py [x86|x64]   (default: x86, the point of this script)
"""
import re
import sys

GL_FILE = r"gl_full.txt"
CPP_OUT = r"..\src\wrapper.cpp"
DEF_OUT = r"..\src\wrapper.def"

# Raw C type -> C++ type used in the generated file. Any pointer/handle type collapses to
# void* (ABI only cares about pointer size/slot, never the pointee), matching Opaque in the
# tslang wrapper. Everything else gets a same-size typedef defined at the top of the file.
POINTER_TYPES = {"HDC", "HGLRC", "HANDLE", "LPVOID", "PROC", "LPCSTR", "GLvoid"}

def is_pointer(c_type):
    t = c_type.strip()
    return "*" in t or t in POINTER_TYPES or t.startswith("LP")

def map_type(c_type):
    t = re.sub(r"^const\s+", "", c_type.strip())
    t = re.sub(r"\bCONST\b", "", t).strip()
    t = re.sub(r"\s+", " ", t).strip()
    if is_pointer(t):
        return "void*"
    return t  # GLenum, GLfloat, DWORD, UINT, BOOL, int, FLOAT, ... - typedef'd below

def parse_args(arg_str):
    arg_str = arg_str.strip()
    if arg_str in ("", "VOID", "void"):
        return []
    parts, depth, cur = [], 0, ""
    for ch in arg_str:
        if ch == "," and depth == 0:
            parts.append(cur); cur = ""
        else:
            if ch in "(<": depth += 1
            elif ch in ")>": depth -= 1
            cur += ch
    parts.append(cur)

    args = []
    for i, p in enumerate(parts):
        p = p.strip()
        if p in ("", "VOID", "void"):
            continue
        m = re.match(r"^(.*?[\s\*])?(\**)\s*([A-Za-z_][A-Za-z0-9_]*)$", p)
        pname = f"p{i}"
        ctype = p
        if m:
            head = (m.group(1) or "") + (m.group(2) or "")
            ident = m.group(3)
            if head.strip() != "":
                ctype = head.strip()
                pname = ident
            else:
                ctype = p
        args.append((pname, map_type(ctype)))
    return args

def parse_gl_file(path):
    text = open(path, encoding="utf-8").read()
    pattern = re.compile(
        r"WINGDIAPI\s+([A-Za-z_][A-Za-z0-9_ \*]*?)\s+APIENTRY\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*;",
        re.MULTILINE
    )
    funcs = []
    for m in pattern.finditer(text):
        ret_c, name, args_c = m.group(1).strip(), m.group(2), m.group(3)
        funcs.append((name, parse_args(args_c), map_type(ret_c)))
    return funcs

# Same table as gen_wrapper.py (kept in sync by hand - small, rarely changes).
WGL_RAW = [
    ("wglCopyContext", "BOOL", ["HGLRC", "HGLRC", "UINT"]),
    ("wglCreateContext", "HGLRC", ["HDC"]),
    ("wglCreateLayerContext", "HGLRC", ["HDC", "int"]),
    ("wglDeleteContext", "BOOL", ["HGLRC"]),
    ("wglGetCurrentContext", "HGLRC", []),
    ("wglGetCurrentDC", "HDC", []),
    ("wglGetProcAddress", "PROC", ["LPCSTR"]),
    ("wglMakeCurrent", "BOOL", ["HDC", "HGLRC"]),
    ("wglShareLists", "BOOL", ["HGLRC", "HGLRC"]),
    ("wglUseFontBitmapsA", "BOOL", ["HDC", "DWORD", "DWORD", "DWORD"]),
    ("wglUseFontBitmapsW", "BOOL", ["HDC", "DWORD", "DWORD", "DWORD"]),
    ("wglUseFontOutlinesA", "BOOL", ["HDC", "DWORD", "DWORD", "DWORD", "FLOAT", "FLOAT", "int", "LPGLYPHMETRICSFLOAT"]),
    ("wglUseFontOutlinesW", "BOOL", ["HDC", "DWORD", "DWORD", "DWORD", "FLOAT", "FLOAT", "int", "LPGLYPHMETRICSFLOAT"]),
    ("wglDescribeLayerPlane", "BOOL", ["HDC", "int", "int", "UINT", "LPLAYERPLANEDESCRIPTOR"]),
    ("wglSetLayerPaletteEntries", "int", ["HDC", "int", "int", "int", "CONST COLORREF *"]),
    ("wglGetLayerPaletteEntries", "int", ["HDC", "int", "int", "int", "COLORREF *"]),
    ("wglRealizeLayerPalette", "BOOL", ["HDC", "int", "BOOL"]),
    ("wglSwapLayerBuffers", "BOOL", ["HDC", "UINT"]),
    ("wglSwapMultipleBuffers", "DWORD", ["UINT", "CONST WGLSWAP *"]),
    ("wglChoosePixelFormat", "int", ["HDC", "CONST PIXELFORMATDESCRIPTOR *"]),
    ("wglDescribePixelFormat", "int", ["HDC", "int", "UINT", "LPPIXELFORMATDESCRIPTOR"]),
    ("wglGetPixelFormat", "int", ["HDC"]),
    ("wglSetPixelFormat", "BOOL", ["HDC", "int", "CONST PIXELFORMATDESCRIPTOR *"]),
    ("wglSwapBuffers", "BOOL", ["HDC"]),
    ("wglGetDefaultProcAddress", "PROC", ["LPCSTR"]),
]

def wgl_funcs():
    out = []
    for name, ret_c, arg_types in WGL_RAW:
        ret = map_type(ret_c)
        args = [(f"p{i}", map_type(t)) for i, t in enumerate(arg_types)]
        out.append((name, args, ret))
    return out

UNKNOWN_EXPORTS = [
    "GlmfBeginGlsBlock", "GlmfCloseMetaFile", "GlmfEndGlsBlock",
    "GlmfEndPlayback", "GlmfInitPlayback", "GlmfPlayGlsRecord",
    "glDebugEntry",
]

TYPEDEFS = """\
// Same-size stand-ins for the Windows/GL typedefs this file needs, defined by hand so we
// never #include <windows.h> (it drags in <wingdi.h>, which declares these wgl*/gl*
// functions itself - as dllimport - and that conflicts with our own dllexport definitions
// of the identical names).
typedef unsigned long DWORD;
typedef int BOOL;
typedef unsigned int UINT;
typedef float FLOAT;
typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef unsigned short GLushort;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef float GLclampf;
typedef double GLdouble;
typedef double GLclampd;

const int MAX_PATH = 260;

// Per-call tracing, OFF by default and deliberately so.
//
// Every exported entry point below can announce itself, which is invaluable when working out
// what a game actually calls - but there are ~370 of them and an id Tech 2-era engine drives
// immediate mode, so glVertex3f alone runs per vertex per frame. Once debug_log.h started
// routing stdout to a real file, an unconditional trace wrote ~3.5 MB/s (about 12 GB/hour) and
// put a formatted file write in the hottest path in the process. It was only ever harmless
// because the output had nowhere to go.
//
// Compile-time rather than a config key: this must cost exactly nothing when off, and a runtime
// check inside glVertex3f is not nothing. Build with -DANAX_TRACE_CALLS=1 when you need it.
#ifndef ANAX_TRACE_CALLS
#define ANAX_TRACE_CALLS 0
#endif

#if ANAX_TRACE_CALLS
#define ANAX_TRACE(name) printf("[opengl32_enh_cpp] call " name "\\n")
#else
#define ANAX_TRACE(name) ((void)0)
#endif

extern "C" {
    __declspec(dllimport) void* __stdcall LoadLibraryA(const char* lpLibFileName);
    __declspec(dllimport) void* __stdcall GetProcAddress(void* hModule, const char* lpProcName);
    __declspec(dllimport) DWORD __stdcall GetLastError(void);
    __declspec(dllimport) UINT __stdcall GetSystemDirectoryA(char* lpBuffer, UINT uSize);
}
"""

# Every fixed-function call that modifies the current matrix. modelview_capture.h is told that
# one happened, never what it was - it reads the driver's resulting matrix rather than replaying
# the algebra. See its header comment.
MATRIX_EDIT_FUNCS = {
    "glLoadIdentity",
    "glLoadMatrixf", "glLoadMatrixd",
    "glMultMatrixf", "glMultMatrixd",
    "glRotatef", "glRotated",
    "glTranslatef", "glTranslated",
    "glScalef", "glScaled",
}

def emit_cpp(funcs):
    lines = []
    lines.append("// AUTO-GENERATED opengl32 interception/passthrough wrapper - C++ x86 proof of concept.")
    lines.append("//")
    lines.append("// Same forwarding logic and debug tracing as wrapper.ts (see generators/gen_wrapper.py),")
    lines.append("// but plain C++ so it can be built with the ordinary MSVC x86 toolchain: the tslang")
    lines.append("// toolchain only has x64 runtime libraries (TypeScriptAsyncRuntime.lib, LLVMSupport.lib)")
    lines.append("// installed right now, so a real wrapper.ts x86 build needs an x86 LLVM/MLIR rebuild")
    lines.append("// first. This file exists to prove the 32-bit build is needed/works before investing in")
    lines.append("// that rebuild - see generators/gen_wrapper_cpp.py.")
    lines.append("//")
    lines.append(f"// NOT wrapped (signature genuinely unknown/undocumented): {', '.join(UNKNOWN_EXPORTS)}.")
    lines.append("")
    lines.append("#include <cstdio>")
    lines.append('#include "pixel_invert.h"')
    lines.append('#include "post_effects.h"')
    lines.append('#include "texture_effect.h"')
    lines.append('#include "texture_filter.h"')
    lines.append('#include "texture_mipmap.h"')
    lines.append('#include "projection_capture.h"')
    lines.append('#include "modelview_capture.h"')
    lines.append('#include "world_capture.h"')
    lines.append('#include "taa_jitter.h"')
    lines.append('#include "window_override.h"')
    lines.append('#include "render_target.h"')
    lines.append('#include "perf_stats.h"')
    lines.append('#include "vr_mode.h"')
    lines.append("")
    lines.append(TYPEDEFS)
    lines.append("static void* g_real = nullptr;")
    lines.append("")
    lines.append("// Resolves the real opengl32.dll's directory via the GetSystemDirectoryA API instead")
    lines.append('// of a hardcoded "C:\\\\Windows\\\\System32\\\\..." literal - Windows doesn\'t have to be')
    lines.append("// installed on the C: drive or named \"Windows\". GetSystemDirectoryA itself always")
    lines.append("// returns the textual \"...\\\\System32\" path, on WOW64 included: it's LoadLibraryA")
    lines.append("// opening that path from this 32-bit process that gets transparently redirected to")
    lines.append("// SysWOW64 by the OS's WOW64 file-system redirector, the same redirection a hardcoded")
    lines.append("// System32 literal would have ridden too - so this change isn't what makes a 32-bit")
    lines.append("// opengl32.dll get found (the redirector already did that), it's what makes the path")
    lines.append("// come from Windows' own API instead of an assumption about where Windows lives.")
    lines.append("static void* EnsureRealOpenGL32() {")
    lines.append("    if (g_real == nullptr) {")
    lines.append("        char sysDir[MAX_PATH];")
    lines.append("        UINT sysDirLen = GetSystemDirectoryA(sysDir, sizeof(sysDir));")
    lines.append("        if (sysDirLen == 0 || sysDirLen >= sizeof(sysDir)) {")
    lines.append('            printf("[opengl32_enh_cpp] FAILED to get system directory, GetLastError=%lu\\n", GetLastError());')
    lines.append("            return nullptr;")
    lines.append("        }")
    lines.append("        char dllPath[MAX_PATH + 16];")
    lines.append('        snprintf(dllPath, sizeof(dllPath), "%s\\\\opengl32.dll", sysDir);')
    lines.append('        printf("[opengl32_enh_cpp] loading real opengl32.dll from %s ...\\n", dllPath);')
    lines.append("        g_real = LoadLibraryA(dllPath);")
    lines.append("        if (g_real == nullptr) {")
    lines.append('            printf("[opengl32_enh_cpp] FAILED to load real opengl32.dll, GetLastError=%lu\\n", GetLastError());')
    lines.append("        } else {")
    lines.append('            printf("[opengl32_enh_cpp] real opengl32.dll loaded OK\\n");')
    lines.append("        }")
    lines.append("    }")
    lines.append("    return g_real;")
    lines.append("}")
    lines.append("")

    for name, args, ret in funcs:
        params_decl = ", ".join(f"{ptype} {pname}" for pname, ptype in args) or "void"
        params_call = ", ".join(pname for pname, _ in args)
        fn_ptr_t = f"__pfn_{name}"
        cache_var = f"__proc_{name}"
        param_types = ", ".join(ptype for _, ptype in args) or "void"
        lines.append(f"typedef {ret} (__stdcall *{fn_ptr_t})({param_types});")
        lines.append(f"static {fn_ptr_t} {cache_var} = nullptr;")
        lines.append("")
        lines.append(f'extern "C" __declspec(dllexport) {ret} __stdcall {name}({params_decl}) {{')
        lines.append(f'    ANAX_TRACE("{name}");')
        lines.append(f"    if ({cache_var} == nullptr) {{")
        lines.append(f'        {cache_var} = ({fn_ptr_t})GetProcAddress(EnsureRealOpenGL32(), "{name}");')
        lines.append(f"        if ({cache_var} == nullptr) {{")
        lines.append(f'            printf("[opengl32_enh_cpp]   {name}: FAILED to resolve, GetLastError=%lu\\n", GetLastError());')
        lines.append("        } else {")
        lines.append(f'            printf("[opengl32_enh_cpp]   {name}: resolved OK\\n");')
        lines.append("        }")
        lines.append("    }")
        if name == "wglSwapBuffers":
            # See modelview_capture.h: last chance to latch this frame's camera, before any
            # stage could read it, and the history rotation afterwards so a stage reading
            # during the chain sees a stable current/previous pair.
            lines.append("    FinalizeCameraForFrame();")
            # See vr_mode.h: makes the chain also deliver its image to the headset.
            lines.append("    VrBeforeEffects();")
            lines.append(f"    ApplySelectedEffect({params_call});")
            # See vr_mode.h: mirrors the finished frame (effects applied) into SteamVR and
            # feeds head/controller input back to the game. A no-op unless vr=1.
            lines.append(f"    VrPresentFrame({params_call});")
            lines.append("    AdvanceCameraHistory();")
            # See projection_capture.h and taa_jitter.h: the projection and jitter histories
            # rotate on the same tick as the camera's, and for the same reason - a stage reads
            # all three as one set describing one frame, so they must agree about which frame
            # that is.
            lines.append("    AdvanceProjectionHistory();")
            lines.append("    AdvanceTaaJitter();")
            # See world_capture.h: invalidated AFTER the effect chain runs, since the chain is
            # the consumer of this frame's world-only capture - invalidating on entry would
            # destroy it before anything could read it.
            lines.append("    InvalidateWorldFrame();")
            # See render_target.h. The order is the whole invariant: the real SwapBuffers has
            # already happened by the time the generated passthrough runs, so arming and
            # binding here means the decision covers the frame that is about to be drawn, and
            # the viewport hook and the capture path read the same latched answer all frame.
            lines.append("    NotifyFrameBoundary();")
            lines.append("    ArmSupersampleForFrame(EnsureRenderTarget());")
            # See perf_stats.h: everything up to here is this frame's work; the real swap's
            # blocking time is measured between these two.
            lines.append(f"    PerfFrameEnd({params_call});")
        if name == "wglCreateContext":
            # See window_override.h: resizes the game's window to config.h's
            # windowWidth/windowHeight (if set) using the HDC the game is about to get a GL
            # context for. Runs before the real call - it's a window property, not something
            # the context creation itself depends on either way.
            lines.append(f"    ApplyWindowSizeOverride({params_call});")
        if name == "glFrustum":
            # See taa_jitter.h: shifts left/right/bottom/top by this frame's sub-pixel jitter
            # offset (if armed - a no-op otherwise) before anything else sees them, so the
            # capture below and the forwarded call at the end of this function - which passes
            # these same four variables, now jittered - both work from the value GL is actually
            # given.
            params_first4 = ", ".join(pname for pname, _ in args[:4])
            # See vr_mode.h: the headset's view replaces the game's, so everything after sees it.
            lines.append(f"    VrOverrideFrustum({params_first4}, {args[4][0]});")
            lines.append(f"    ApplyTaaJitterToFrustumFromCurrentViewport({params_first4});")
            # See projection_capture.h: records the frustum GL is actually given - which is not
            # always what the game itself asked for, since the jitter call above may have shifted
            # it - because that is the matrix the depth buffer for this frame is rendered with, so
            # every depth-consuming stage unprojects correctly against it with no need to know
            # jitter happened at all. This deliberately falls through to the normal passthrough
            # below rather than calling cache_var itself, since the (possibly jittered) call must
            # still reach the real driver.
            lines.append(f"    CaptureProjectionFrustum({params_call});")
            # See modelview_capture.h: the same call also marks the start of a world pass, which
            # is what tells the camera capture that the modelview it is about to see is the
            # camera's and not the HUD's.
            lines.append("    NotifyWorldProjection();")
            # See world_capture.h: the same arm also tells the world-only frame capture that a
            # world pass has begun, so the first glOrtho after it is the pre-HUD instant.
            lines.append("    NotifyWorldPassBegan();")
            # See texture_mipmap.h - the only signal that separates world content from HUD.
            lines.append("    NotifyMipmapWorldPass();")
        if name == "glOrtho":
            # The other half of that discrimination - the 2D/HUD pass begins here.
            lines.append("    NotifyTwoDProjection();")
            lines.append("    NotifyTwoDPassBegan();")
            lines.append("    NotifyMipmapTwoDPass();")
            lines.append("    VrOverrideOrtho();")
        if name == "glMatrixMode":
            lines.append(f"    NotifyMatrixMode({params_call});")
        if name == "glPushMatrix":
            lines.append("    NotifyMatrixPush();")
        if name == "glPopMatrix":
            lines.append("    NotifyMatrixPop();")
        if name in MATRIX_EDIT_FUNCS:
            lines.append("    NotifyMatrixEdited();")
        # See texture_mipmap.h: every one of these is recording only, and falls through to
        # the hook or passthrough underneath unchanged. The generation itself happens at DRAW
        # time, not here, because nothing about an upload says whether the texture is world
        # content or HUD artwork - only the projection in force when it is drawn does.
        if name == "glBindTexture":
            lines.append("    if (%s == 0x0DE1) NotifyTextureBound(%s);"
                         % (args[0][0], args[1][0]))
        if name == "glDeleteTextures":
            lines.append("    NotifyTexturesDeleted((const unsigned int*)%s, (int)%s);"
                         % (args[1][0], args[0][0]))
        if name == "glTexImage2D":
            lines.append("    if (%s == 0x0DE1) NotifyBoundTextureLevelUploaded(%s);"
                         % (args[0][0], args[1][0]))
        # See render_target.h: the game's viewport is the reference this module scales
        # everything against, so it is recorded BEFORE being scaled, and then the scaled
        # values are what reach the driver. glScissor only scales - a scissor rectangle is
        # never the frame's full-frame viewport and must not be latched as one.
        if name == "glViewport":
            lines.append("    NotifyGameViewport(%s, %s, %s, %s);"
                         % (args[0][0], args[1][0], args[2][0], args[3][0]))
            lines.append(f"    VrNoteViewport({params_call});")
            lines.append("    ScaleGameRect(%s, %s, %s, %s);"
                         % (args[0][0], args[1][0], args[2][0], args[3][0]))
            lines.append(f"    VrOverrideRect({params_call});")
        # See render_target.h: window-system buffer names are invalid while the game draws into
        # the supersampling framebuffer object.
        if name in ("glDrawBuffer", "glReadBuffer"):
            if name == "glDrawBuffer":
                lines.append(f"    VrNoteDrawBuffer({params_call});")
            lines.append("    %s = TranslateGameColorBuffer(%s);" % (args[0][0], args[0][0]))
        if name == "glScissor":
            lines.append("    ScaleGameRect(%s, %s, %s, %s);"
                         % (args[0][0], args[1][0], args[2][0], args[3][0]))
            lines.append(f"    VrOverrideRect({params_call});")
        # The draw path. glBegin covers immediate mode, which is what an id Tech 2-era engine
        # actually uses; the two array entry points are here so a modern caller is covered too.
        if name in ("glBegin", "glDrawArrays", "glDrawElements"):
            lines.append("    ApplyAutoMipmapForDraw();")
            lines.append("    PerfCountDraw();")
        if name == "glTexImage2D":
            # See texture_effect.h: decides whether to run this upload through the configured
            # texture effect and calls cache_var itself (with either the original pixels or
            # the transformed ones, same width/height either way), so this skips the default
            # passthrough line below.
            lines.append(f"    ApplyTextureEffectUpload({cache_var}, {params_call});")
        elif name == "glTexParameteri":
            # See texture_filter.h: decides whether to upgrade this call (forced trilinear +
            # anisotropic filtering) and calls cache_var itself either way, so this skips the
            # default passthrough line below.
            lines.append(f"    ApplyTextureFilterOverride({cache_var}, {params_call});")
        elif name == "glTexParameterf":
            # Float-parameter twin of the above - see texture_filter.h.
            lines.append(f"    ApplyTextureFilterOverrideF({cache_var}, {params_call});")
        elif name == "wglSwapBuffers":
            # See render_target.h: BindRenderTarget() must run after the real SwapBuffers
            # returns, not before it, so this can't fall through to the generic passthrough
            # below - it needs the real call's result held long enough to bind afterward.
            lines.append(f"    BOOL __swapResult = VrHoldSwap() ? 1 : {cache_var}({params_call});")
            lines.append("    BindRenderTarget();")
            lines.append("    VrBeginFrame();")
            lines.append("    PerfFrameBegin();")
            lines.append("    return __swapResult;")
        elif name == "glTexSubImage2D":
            # See texture_mipmap.h: must run AFTER the real call, since it rebuilds a chain we
            # generated from the level 0 content this call has just written.
            lines.append(f"    {cache_var}({params_call});")
            lines.append("    if (%s == 0x0DE1) NotifyBoundTextureSubImageUploaded(%s);"
                         % (args[0][0], args[1][0]))
        elif ret == "void":
            lines.append(f"    {cache_var}({params_call});")
            if name == "glLoadIdentity":
                lines.append("    VrAfterLoadIdentity();")
        else:
            lines.append(f"    return {cache_var}({params_call});")
        lines.append("}")
        lines.append("")

    return "\n".join(lines)

def emit_def(funcs, dll_name):
    lines = [f"LIBRARY {dll_name}", "EXPORTS"]
    for name, _, _ in funcs:
        lines.append(f"    {name}")
    return "\n".join(lines) + "\n"

def main():
    gl_funcs = parse_gl_file(GL_FILE)
    wgl = wgl_funcs()
    all_funcs = gl_funcs + wgl
    names = set()
    dups = [n for n, _, _ in all_funcs if n in names or names.add(n)]
    print(f"GL functions parsed: {len(gl_funcs)}")
    print(f"WGL functions:       {len(wgl)}")
    print(f"Total:               {len(all_funcs)}")
    print(f"Duplicates:          {dups}")

    with open(CPP_OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(emit_cpp(all_funcs))
    print(f"Written: {CPP_OUT}")

    with open(DEF_OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(emit_def(all_funcs, "opengl32_enh32"))
    print(f"Written: {DEF_OUT}")

if __name__ == "__main__":
    main()
