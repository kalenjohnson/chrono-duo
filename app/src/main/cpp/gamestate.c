// Reads live game state out of libchrono.so for the second-screen UI.
//
// Layout facts recovered from the binary (see NOTES.md):
//   ChronoCanvas::getInstance()            exported, returns the root singleton
//   cSfcWork                               embedded object at canvas + 0x40
//   cSfcWork::GetCharaData(i)              returns this + 0x6924 + i*0x154
//   virtual SNES memory                    pointer held in object members
//                                          (e.g. SceneBattle+0x8); bank $7E
//                                          lives at index 0x20000
#define _GNU_SOURCE
#include <jni.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <elf.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include <time.h>
#include <android/log.h>
#include <zlib.h>

#define TAG "ChronoDuoNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define SFC_WORK_OFFSET   0x40
#define CHARA_BASE        0x6924
#define CHARA_STRIDE      0x154
// cSfcWork::GetSendBtlDataa(): ldr x0, [x0, 0xc0f0]; ret -- heap ptr to battle data.
#define GETSENDBTLDATA_OFFSET 0xc0f0
// ChronoCanvas::getFieldMapName() (0x5577a0) loads the current field-map id
// via `ldrsw x11, [x9, #0x98c]` where x9 = this+0x11974, i.e. the id is a
// plain sign-extended int32 at ChronoCanvas+0x12300. The ctor independently
// places this inside the embedded FIELD_MAp struct at canvas+0x112e8, so the
// id also reads as FIELD_MAp+0x1018 -- see fieldmap_id_report.md.
#define FIELD_MAP_ID_OFFSET 0x12300

static void *(*p_getInstance)(void);
static uint8_t **g_asm_mem_slot;  // libchrono base + 0xbeeba8: virtual SNES memory ptr
static void *(*p_dir_getInstance)(void);
static void *(*p_node_getName)(void *);      // returns const std::string&
static void *(*p_node_getChildren)(void *);  // returns cocos2d::Vector<Node*>&
static int   (*p_node_isVisible)(void *);
static void  (*p_node_setVisible)(void *, int);
static void  (*p_node_setPosition)(void *, const void *); // (this, const Vec2*)
// nsSpriteUtils::setCascadeOpacityEnabledRecursive(Node*, bool) -- plain free
// function (not a Node member): recursively flips cascade-opacity on so a
// later setOpacity() on the container actually propagates to its children
// instead of only dimming the container itself.
static void  (*p_setCascadeOpacityEnabledRecursive)(void *, int);
static void  (*p_node_setOpacity)(void *, uint8_t); // instance: (this, GLubyte)
// nsBattleListMenu::BattleListMenuBase::getElement(int) const -- bounds-
// checked accessor into the submenu's row button Node tree (ScrollView's
// inner container, not exposed via Node::getChildren -- see collect_battle_
// list). Returns the row's button Node* or NULL if out of range.
static void  *(*p_list_getElement)(void *, int);
// nsMenu::nsInput::Manager::sendCallback(EventType, int) -- forwards straight
// to the owning list menu's input lambda, i.e. exactly what a row click does
// once the touch machinery is stripped away (see nativeCommitBattleListRow).
static void  (*p_input_sendCallback)(void *, int, int);

// cocos2d::Size/Vec2 are HFAs (two floats) -- returned in s0/s1 per the arm64
// AAPCS, so plain C struct-by-value declarations match the real ABI.
typedef struct { float w, h; } CCSize;
typedef struct { float x, y; } CCVec2;
static int safe_read(const void *addr, void *out, size_t len);
// Live overworld-map capture tick (definition at the end of this file);
// called from nativeEnforceUiTick with the scene it already resolved.
static void world_map_tick(void *scene);
// WorldScene -> WorldImpl -> WorldMap resolver (defined near world_map_tick,
// at the end of this file); forward-declared so the design-zoom re-center
// fix (dz_fix_world_root, design zoom part 2) can use it well before its definition.
static void *wm_resolve(void *scene);
// Direct heap float write (defined in the fast-forward section, end of this
// file); forward-declared so the design-zoom re-center fix can use it too --
// see plain_write_f32's own comment for why a plain store is safe here.
static void plain_write_f32(void *addr, float val);
// libc++ std::string reader (defined later in the file); forward-declared so
// the addImage/createTexture hooks below (which run well before the
// definition) can use it, same as safe_read above.
static const char *sso_cstr(void *str, char *buf, int cap);

// cocos2d::Node member offsets (3.14.1 arm64, from accessor disassembly):
// getPosition->this+0x50, getAnchorPoint->+0x78, getContentSize->+0x80,
// getParent->ldr [this,#0x190], isVisible->ldrb [this,#0x1f9]
#define NODE_POSITION 0x50
#define NODE_ANCHOR   0x78
#define NODE_CONTENT  0x80
#define NODE_PARENT   0x190
#define NODE_VISIBLE  0x1f9
// _tag (int) derived, not disassembled: walking cocos2d/2d/CCNode.h's
// protected member list in declaration order from _parent (trusted +0x190)
// -- Node* _parent(8) @0x190, Director* _director(8) @0x198, int _tag(4)
// @0x1a0 -- and continuing the same walk through _name/_hashOfName/
// _userData/_userObject/_glProgramState/_scheduler/_actionManager/
// _eventDispatcher/_running lands bool _visible at exactly 0x1f9, matching
// the independently-trusted NODE_VISIBLE constant with zero slack. That
// exact match validates the counting (including the earlier Mat4-sized
// _modelViewTransform/_transform/_inverse block between _contentSize and
// _parent, since NODE_PARENT=0x190 was hit exactly too), so 0x1a0 is used
// with confidence.
#define NODE_TAG 0x1a0
// Opacity (_displayedOpacity/_realOpacity, GLubyte) is intentionally NOT
// offset here: the fields after _visible depend on whether
// CC_ENABLE_SCRIPT_BINDING was compiled in (it inserts two ints + an enum
// before _componentContainer), which cannot be determined from the header
// alone and isn't covered by any trusted accessor offset in this file, so
// getting it wrong would silently print garbage. Skipped.
// cocos2d::Label's _utf8Text (CCLabel.h L691) is also skipped: Label uses
// multiple inheritance (Node, LabelProtocol, BlendProtocol) and _utf8Text
// sits after ~70 lines of intervening protected members (CCLabel.h
// L623-691) with no trusted accessor offset to anchor a derivation the way
// NODE_PARENT/NODE_VISIBLE anchor the Node fields above -- not confidently
// derivable from the header alone.

// World-space center of a node via pure safe_read parent-chain walk (ignores
// scale/rotation — fine for the unscaled battle menu). Engine transform calls
// (convertToWorldSpace) crashed on mid-destruction toggles; this cannot.
static int node_world_center(void *node, float *ox, float *oy) {
    float pt[2], cs0[2];
    if (!safe_read((uint8_t *)node + NODE_CONTENT, cs0, 8)) return 0;
    pt[0] = cs0[0] * 0.5f;
    pt[1] = cs0[1] * 0.5f;
    void *n = node;
    for (int i = 0; i < 12 && n; i++) {
        float pos[2], anc[2], csz[2];
        void *parent;
        if (!safe_read((uint8_t *)n + NODE_POSITION, pos, 8)) return 0;
        if (!safe_read((uint8_t *)n + NODE_ANCHOR, anc, 8)) return 0;
        if (!safe_read((uint8_t *)n + NODE_CONTENT, csz, 8)) return 0;
        if (!safe_read((uint8_t *)n + NODE_PARENT, &parent, 8)) return 0;
        pt[0] = pos[0] + (pt[0] - anc[0] * csz[0]);
        pt[1] = pos[1] + (pt[1] - anc[1] * csz[1]);
        n = parent;
    }
    *ox = pt[0];
    *oy = pt[1];
    return 1;
}

// cocos2d-x 3.14.1: virtual const Size& getContentSize() const — returns a
// REFERENCE (pointer in x0), not a by-value HFA; read the floats through it.
static const void *(*p_node_getContentSize)(void *);
static uint8_t *g_lib_base;

// A live cocos object's vtable must point into libchrono.so's mapping; stale
// or reused heap can pass the RTTI readability checks with a garbage vtable
// whose virtual dispatch (inside convertToWorldSpace) jumps to junk.
static int vtable_in_libchrono(void *obj) {
    void *vt;
    if (!g_lib_base || !safe_read(obj, &vt, 8)) return 0;
    uintptr_t delta = (uintptr_t)vt - (uintptr_t)g_lib_base;
    return delta < 0x1000000;
}
static CCVec2 (*p_node_convertToWorldSpace)(void *, const CCVec2 *);

// std::string returned by value (sret) from ChronoCanvas::getFieldMapName()
typedef struct { uint8_t raw[24]; } CppStr;
static CppStr (*p_getFieldMapName)(void *);
static char g_map_name[64];

// Asm::GetAddrY8 reads the memory base from an unnamed static at 0xbeeba8
// (bank $7E maps to +0x20000, bank $7F to +0x10000 within it).
#define ASM_MEM_GLOBAL 0xbeeba8

static uint8_t *sfc_work(void) {
    if (!p_getInstance) return NULL;
    uint8_t *canvas = (uint8_t *)p_getInstance();
    if (!canvas) return NULL;
    return canvas + SFC_WORK_OFFSET;
}

static int plausible_ptr(void *p) {
    // strip the top-byte tag (Android heap pointers are TBI-tagged, e.g. 0xb4...)
    uintptr_t v = (uintptr_t)p & 0x00ffffffffffffffull;
    return v > 0x1000000ull && v < (1ull << 48) && (v & 7) == 0;
}

JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeAttach(JNIEnv *env, jclass cls) {
    void *h = dlopen("libchrono.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = RTLD_DEFAULT;
    p_getInstance = (void *(*)(void)) dlsym(h, "_ZN12ChronoCanvas11getInstanceEv");
    if (p_getInstance) {
        Dl_info info;
        if (dladdr((void *)p_getInstance, &info) && info.dli_fbase) {
            g_lib_base = (uint8_t *)info.dli_fbase;
            g_asm_mem_slot = (uint8_t **)(g_lib_base + ASM_MEM_GLOBAL);
        }
    }
    p_getFieldMapName = (CppStr (*)(void *)) dlsym(h, "_ZNK12ChronoCanvas15getFieldMapNameEv");
    p_dir_getInstance = (void *(*)(void)) dlsym(h, "_ZN7cocos2d8Director11getInstanceEv");
    p_node_getName = (void *(*)(void *)) dlsym(h, "_ZNK7cocos2d4Node7getNameEv");
    p_node_getChildren = (void *(*)(void *)) dlsym(h, "_ZN7cocos2d4Node11getChildrenEv");
    p_node_isVisible = (int (*)(void *)) dlsym(h, "_ZNK7cocos2d4Node9isVisibleEv");
    p_node_setVisible = (void (*)(void *, int)) dlsym(h, "_ZN7cocos2d4Node10setVisibleEb");
    p_node_setPosition = (void (*)(void *, const void *))
        dlsym(h, "_ZN7cocos2d4Node11setPositionERKNS_4Vec2E");
    p_node_getContentSize = (const void *(*)(void *)) dlsym(h, "_ZNK7cocos2d4Node14getContentSizeEv");
    p_node_convertToWorldSpace = (CCVec2 (*)(void *, const CCVec2 *))
        dlsym(h, "_ZNK7cocos2d4Node19convertToWorldSpaceERKNS_4Vec2E");
    p_setCascadeOpacityEnabledRecursive = (void (*)(void *, int))
        dlsym(h, "_ZN13nsSpriteUtils33setCascadeOpacityEnabledRecursiveEPN7cocos2d4NodeEb");
    p_node_setOpacity = (void (*)(void *, uint8_t)) dlsym(h, "_ZN7cocos2d4Node10setOpacityEh");
    p_list_getElement = (void *(*)(void *, int))
        dlsym(h, "_ZNK16nsBattleListMenu18BattleListMenuBase10getElementEi");
    p_input_sendCallback = (void (*)(void *, int, int))
        dlsym(h, "_ZN6nsMenu7nsInput7Manager12sendCallbackENS0_9EventTypeEi");
    LOGI("attach: getInstance=%p canvas=%p asm_slot=%p director=%p", (void *)p_getInstance,
         p_getInstance ? p_getInstance() : NULL, (void *)g_asm_mem_slot,
         (void *)p_dir_getInstance);
    return p_getInstance != NULL;
}

// ---------------------------------------------------------------------------
// Pixel graphics: GOT-patch cocos2d::Texture2D::setAntiAliasTexParameters()'s
// R_AARCH64_JUMP_SLOT relocation to redirect to Texture2D::
// setAliasTexParameters() instead. cocos2d-x calls the AntiAlias (GL_LINEAR)
// path by default for every texture it loads (mapchips, character sheets,
// battle art, ...); redirecting that one JUMP_SLOT makes every such call set
// GL_NEAREST instead, with zero reimplementation of GL state logic -- see
// pixel_filter_report.md. cocos2d::FontAtlas has its own separate alias/
// antialias pair (not Texture2D's), so text glyph rendering is untouched.
// ---------------------------------------------------------------------------

#define PIXEL_SYM_ANTIALIAS "_ZN7cocos2d9Texture2D25setAntiAliasTexParametersEv"
#define PIXEL_SYM_ALIAS     "_ZN7cocos2d9Texture2D21setAliasTexParametersEv"
// Sanity-log-only expectation from the disassembly report (libchrono.so
// v2.1.5) -- NOT relied on; the real slot is always found by walking the
// ELF's own JUMP_SLOT relocations at runtime (below).
#define PIXEL_EXPECTED_GOT_OFFSET 0xbd65b8UL

static uint8_t   *g_pixel_lib_base;    // load bias (== dli_fbase, same convention as g_lib_base)
static uintptr_t *g_pixel_got_slot;    // resolved GOT slot address, or NULL until first call
static uintptr_t  g_pixel_orig_value;  // slot's original value (setAntiAliasTexParameters' address)
static int        g_pixel_orig_saved;
static void       *g_pixel_alias_addr; // live address of setAliasTexParameters (redirect target)

// Reads /proc/self/maps to find the rwx protection currently applied to the
// page containing `addr`. Returns -1 if the address isn't found in any
// mapping (caller should fall back to a conservative PROT_READ).
static int pixel_page_prot_at(uintptr_t addr) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[512];
    int prot = -1;
    while (fgets(line, sizeof(line), f)) {
        unsigned long start, end;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3) continue;
        if (addr >= start && addr < end) {
            prot = 0;
            if (perms[0] == 'r') prot |= PROT_READ;
            if (perms[1] == 'w') prot |= PROT_WRITE;
            if (perms[2] == 'x') prot |= PROT_EXEC;
            break;
        }
    }
    fclose(f);
    return prot;
}

// Walks the ELF image mapped at `base` (load bias == base, the same
// assumption g_lib_base/ASM_MEM_GLOBAL already rely on elsewhere in this
// file) to find the PT_DYNAMIC segment, then its DT_JMPREL/DT_PLTRELSZ/
// DT_SYMTAB/DT_STRTAB entries, and returns the runtime address of the
// R_AARCH64_JUMP_SLOT relocation whose symbol name equals `sym_name` (NULL
// if not found or the ELF/dynamic structure looks wrong).
static uintptr_t *pixel_find_jump_slot(uint8_t *base, const char *sym_name) {
    Elf64_Ehdr *eh = (Elf64_Ehdr *) base;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) {
        LOGE("pixel-gfx: bad ELF magic at base %p", (void *) base);
        return NULL;
    }
    Elf64_Phdr *ph = (Elf64_Phdr *) (base + eh->e_phoff);
    Elf64_Dyn *dyn = NULL;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC) {
            dyn = (Elf64_Dyn *) (base + ph[i].p_vaddr);
            break;
        }
    }
    if (!dyn) {
        LOGE("pixel-gfx: no PT_DYNAMIC segment found");
        return NULL;
    }

    Elf64_Rela *jmprel = NULL;
    Elf64_Sym *symtab = NULL;
    const char *strtab = NULL;
    size_t pltrelsz = 0;
    for (Elf64_Dyn *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
            case DT_JMPREL:   jmprel = (Elf64_Rela *) (base + d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltrelsz = (size_t) d->d_un.d_val; break;
            case DT_SYMTAB:   symtab = (Elf64_Sym *) (base + d->d_un.d_ptr); break;
            case DT_STRTAB:   strtab = (const char *) (base + d->d_un.d_ptr); break;
            default: break;
        }
    }
    if (!jmprel || !symtab || !strtab || !pltrelsz) {
        LOGE("pixel-gfx: missing dynamic entries (jmprel=%p symtab=%p strtab=%p pltrelsz=%zu)",
             (void *) jmprel, (void *) symtab, (void *) strtab, pltrelsz);
        return NULL;
    }

    size_t count = pltrelsz / sizeof(Elf64_Rela);
    for (size_t i = 0; i < count; i++) {
        Elf64_Rela *r = &jmprel[i];
        if (ELF64_R_TYPE(r->r_info) != R_AARCH64_JUMP_SLOT) continue;
        uint32_t symidx = (uint32_t) ELF64_R_SYM(r->r_info);
        const char *name = strtab + symtab[symidx].st_name;
        if (strcmp(name, sym_name) == 0) {
            LOGI("pixel-gfx: %s slot at base+0x%lx (expected 0x%lx for v2.1.5)",
                 sym_name, (unsigned long) r->r_offset,
                 (unsigned long) PIXEL_EXPECTED_GOT_OFFSET);
            return (uintptr_t *) (base + r->r_offset);
        }
    }
    LOGE("pixel-gfx: symbol %s not found among %zu JUMP_SLOT relocations", sym_name, count);
    return NULL;
}

// ---------------------------------------------------------------------------
// Pixel graphics, mechanism 2: GOT-patch glTexParameteri/glTexParameterf.
//
// The setAntiAliasTexParameters redirect above only covers calls that go
// through cocos2d-x's Texture2D helper methods; the live result was that the
// redirect applied (log confirmed) but the rendered game looked unchanged --
// so some texture filters must be set another way (direct internal calls,
// RenderTexture, or similar) that never touches setAntiAliasTexParameters/
// setAliasTexParameters at all. libchrono imports glTexParameteri and
// (maybe) glTexParameterf from libGLESv2.so; those are still ordinary
// R_AARCH64_JUMP_SLOT relocations in libchrono's own PLT (pixel_find_jump_
// slot walks by symbol name and doesn't care whether the target is defined
// inside libchrono or an external import), so the same GOT-patch mechanism
// works here: point the slot at a small trampoline that rewrites any
// *_LINEAR* MIN/MAG filter to its *_NEAREST* equivalent, then forwards to
// the real GL entrypoint (resolved once via dlsym before patching).
//
// NOTE: this rewrites every glTexParameter{i,f} call libchrono makes,
// including text/glyph textures -- FontAtlas has its own separate alias/
// antialias pair from Texture2D's, but if glyph textures still end up going
// through glTexParameteri somewhere, they get nearest-filtered too. Accepted
// for now; a per-texture exemption could be added later by tracking
// glBindTexture/glTexImage2D texture ids/sizes and skipping the rewrite for
// ones that look like glyph atlases.
// ---------------------------------------------------------------------------

typedef unsigned int GLenum;
typedef int          GLint;
typedef float         GLfloat;
typedef int          GLsizei;

#define GL_TEXTURE_MAG_FILTER      0x2800
#define GL_TEXTURE_MIN_FILTER      0x2801
#define GL_NEAREST                 0x2600
#define GL_LINEAR                  0x2601
#define GL_NEAREST_MIPMAP_NEAREST  0x2700
#define GL_LINEAR_MIPMAP_NEAREST   0x2701
#define GL_NEAREST_MIPMAP_LINEAR   0x2702
#define GL_LINEAR_MIPMAP_LINEAR    0x2703

#define PIXEL_SYM_TEXPARAMI "glTexParameteri"
#define PIXEL_SYM_TEXPARAMF "glTexParameterf"

static uintptr_t *g_pixel_texpi_slot;
static uintptr_t  g_pixel_texpi_orig;
static int        g_pixel_texpi_orig_saved;
static uintptr_t *g_pixel_texpf_slot;
static uintptr_t  g_pixel_texpf_orig;
static int        g_pixel_texpf_orig_saved;

static void (*p_real_glTexParameteri)(GLenum target, GLenum pname, GLint param);
static void (*p_real_glTexParameterf)(GLenum target, GLenum pname, GLfloat param);

// Rewrites a LINEAR* filter value to its NEAREST* equivalent for MIN/MAG
// filter pnames only; everything else (including non-filter pnames such as
// wrap modes) passes through unchanged.
static GLint pixel_rewrite_filter(GLenum pname, GLint param) {
    if (pname != GL_TEXTURE_MIN_FILTER && pname != GL_TEXTURE_MAG_FILTER) return param;
    switch (param) {
        case GL_LINEAR:                return GL_NEAREST;
        case GL_LINEAR_MIPMAP_LINEAR:
        case GL_LINEAR_MIPMAP_NEAREST:
        case GL_NEAREST_MIPMAP_LINEAR: return GL_NEAREST_MIPMAP_NEAREST;
        default:                       return param;
    }
}

// Rate-limited (pname,param) rewrite logging -- dedup'd against a small
// static set so the hook firing is visible in logcat (useful to confirm the
// mechanism is live) without flooding it, since a real rewrite can happen on
// every texture bind.
#define PIXEL_LOG_SEEN_MAX 32
static uint32_t g_pixel_log_seen[PIXEL_LOG_SEEN_MAX]; // (pname<<16)^orig, 0 = empty
static int      g_pixel_log_seen_count;

static void pixel_log_rewrite_once(const char *fn, GLenum pname, GLint orig, GLint rewritten) {
    if (orig == rewritten) return; // not actually a rewrite -- nothing to log
    uint32_t key = ((uint32_t) pname << 16) ^ (uint32_t) (orig & 0xffff);
    for (int i = 0; i < g_pixel_log_seen_count; i++) {
        if (g_pixel_log_seen[i] == key) return;
    }
    if (g_pixel_log_seen_count < PIXEL_LOG_SEEN_MAX) {
        g_pixel_log_seen[g_pixel_log_seen_count++] = key;
    }
    LOGI("pixel-gfx: %s rewrote pname=0x%x 0x%x -> 0x%x", fn, pname, orig, rewritten);
}

// Total glTexParameteri calls that actually rewrote a LINEAR* filter value
// (i.e. rewritten != original) -- diagnostic counter, see nativeLogPixelStats
// and Java_..._nativeSetPixelGraphics's periodic dump below.
static uint32_t g_pixel_texparami_rewrites;

static void hooked_glTexParameteri(GLenum target, GLenum pname, GLint param) {
    GLint rewritten = pixel_rewrite_filter(pname, param);
    if (rewritten != param) g_pixel_texparami_rewrites++;
    pixel_log_rewrite_once("glTexParameteri", pname, param, rewritten);
    if (p_real_glTexParameteri) p_real_glTexParameteri(target, pname, rewritten);
}

static void hooked_glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    GLint rewritten = pixel_rewrite_filter(pname, (GLint) param);
    pixel_log_rewrite_once("glTexParameterf", pname, (GLint) param, rewritten);
    if (p_real_glTexParameterf) p_real_glTexParameterf(target, pname, (GLfloat) rewritten);
}

// ---------------------------------------------------------------------------
// Pixel graphics, mechanism 3 (diagnostic only): GOT-patch glTexImage2D and
// glGenerateMipmap, same PLT-walk mechanism as glTexParameteri/f above. These
// don't rewrite anything -- they just forward to the real entrypoint after
// logging what the game actually uploads, so we can see texture sizes/
// formats/types independent of whatever glTexParameter{i,f} is doing to the
// filter state. See Java_..._nativeSetPixelGraphics and nativeLogPixelStats.
// ---------------------------------------------------------------------------

#define PIXEL_SYM_TEXIMAGE2D  "glTexImage2D"
#define PIXEL_SYM_GENMIPMAP   "glGenerateMipmap"

static uintptr_t *g_pixel_teximg_slot;
static uintptr_t  g_pixel_teximg_orig;
static int        g_pixel_teximg_orig_saved;
static uintptr_t *g_pixel_genmip_slot;
static uintptr_t  g_pixel_genmip_orig;
static int        g_pixel_genmip_orig_saved;

static void (*p_real_glTexImage2D)(GLenum target, GLint level, GLint internalformat,
                                    GLsizei width, GLsizei height, GLint border,
                                    GLenum format, GLenum type, const void *pixels);
static void (*p_real_glGenerateMipmap)(GLenum target);

// Running counters, dumped periodically below and on demand via
// nativeLogPixelStats.
static uint32_t g_pixel_teximage_calls;
static uint32_t g_pixel_genmipmap_calls;

// After the first 40 logged calls, dedup further texImage2D logging against
// this small table so a distinct (width,height,internalformat) still gets
// one line without flooding logcat on every re-upload of the same texture.
#define PIXEL_TEXIMG_SEEN_MAX 64
typedef struct {
    GLsizei width;
    GLsizei height;
    GLenum  internalformat;
} pixel_teximg_seen_t;
static pixel_teximg_seen_t g_pixel_teximg_seen[PIXEL_TEXIMG_SEEN_MAX];
static int g_pixel_teximg_seen_count;

// ---------------------------------------------------------------------------
// Pixel graphics, mechanism 4: 2x2 decimation of pre-upscaled art on upload.
//
// The game's art assets ship pre-upscaled ~2x with smoothing baked in
// (512x512 RGBA sprite sheets, 32x32 map chips for what were 16x16 SNES
// tiles, and the CPU-composited 768x448 field index texture). GL_NEAREST
// alone (mechanism 1/2 above) stops the *filtering* from blurring things
// further, but it can't undo the smoothing already baked into the upscaled
// pixels themselves. Decimating every RGBA/UNSIGNED_BYTE upload down to one
// texel per 2x2 block approximates the original 1x pixel art.
//
// RenderTexture framebuffers create their backing texture via glTexImage2D
// with pixels == NULL (no initial data) -- the NULL check below skips those,
// so framebuffer sizes are left intact. glTexSubImage2D is not imported by
// libchrono (checked against its import list), so partial updates can't
// bypass this; every glTexImage2D upload of a given texture is decimated
// the same way, so re-uploads stay consistent.
// ---------------------------------------------------------------------------

#define GL_RGBA           0x1908
#define GL_UNSIGNED_BYTE  0x1401

// Set by nativeSetPixelDecimate; default off. Java flips it on right after
// nativeSetPixelGraphics() when the pixel-graphics pref is enabled -- see
// GameState.applyPixelGraphicsPref.
static int g_pixel_decimate;

// Known font/UI atlases that should NOT be decimated (e.g. sizes that are
// already 1x, or that don't tolerate losing half their resolution). Empty
// for now -- fill in from observation (logcat "pixel-gfx: decimated ..."
// lines vs. in-game visual inspection) if a specific WxH turns out to need
// exemption.
typedef struct { GLsizei width, height; } pixel_decimate_exempt_t;
static const pixel_decimate_exempt_t g_pixel_decimate_exempt[] = {
    // Placeholder -- {0,0} never matches a real texture (decimation only
    // ever considers width,height >= 64), so the list is effectively empty.
    // Add real { width, height } entries here as they're identified.
    {0, 0},
};
#define PIXEL_DECIMATE_EXEMPT_COUNT \
    (sizeof(g_pixel_decimate_exempt) / sizeof(g_pixel_decimate_exempt[0]))

static int pixel_decimate_is_exempt(GLsizei width, GLsizei height) {
    for (size_t i = 0; i < PIXEL_DECIMATE_EXEMPT_COUNT; i++) {
        if (g_pixel_decimate_exempt[i].width == width &&
            g_pixel_decimate_exempt[i].height == height) {
            return 1;
        }
    }
    return 0;
}

// 0 = take the 2x2 block's top-left texel (pixel (2x,2y)); 1 = take the
// block's most common color (majority vote across the 4 texels), falling
// back to top-left when no color repeats.
#define PIXEL_DECIMATE_MODE 0

// Picks the output color for one 2x2 source block. `p` holds the 4 texels
// in row-major order: p[0]=(2x,2y), p[1]=(2x+1,2y), p[2]=(2x,2y+1),
// p[3]=(2x+1,2y+1).
static uint32_t pixel_decimate_pick(const uint32_t p[4]) {
#if PIXEL_DECIMATE_MODE == 1
    int best_count = 0;
    uint32_t best = p[0];
    for (int i = 0; i < 4; i++) {
        int count = 0;
        for (int j = 0; j < 4; j++) {
            if (p[j] == p[i]) count++;
        }
        if (count > best_count) {
            best_count = count;
            best = p[i];
        }
    }
    // No repeated color anywhere in the block (best_count == 1, all four
    // distinct) -- no real majority, fall back to top-left.
    if (best_count < 2) return p[0];
    return best;
#else
    (void) p[1]; (void) p[2]; (void) p[3]; // unused in top-left mode
    return p[0];
#endif
}

// Heap scratch buffer for the decimated (width/2 x height/2 x 4 bytes)
// output, grown as needed and kept (not freed) between calls -- textures
// only get bigger up to the game's largest asset, so steady-state this
// allocates once.
static uint8_t *g_pixel_decimate_buf;
static size_t   g_pixel_decimate_buf_cap;

static uint8_t *pixel_decimate_scratch(size_t needed) {
    if (needed > g_pixel_decimate_buf_cap) {
        uint8_t *grown = (uint8_t *) realloc(g_pixel_decimate_buf, needed);
        if (!grown) return NULL;
        g_pixel_decimate_buf = grown;
        g_pixel_decimate_buf_cap = needed;
    }
    return g_pixel_decimate_buf;
}

// Heap scratch buffer for the compressed ".rgbz" file's raw bytes (header +
// zlib stream), read whole into RAM before inflating into
// g_pixel_decimate_buf above -- grown as needed and kept between calls, same
// rationale as g_pixel_decimate_buf. GL-thread-only (mechanism 5, below), so
// no locking needed for the buffer itself (g_tex_repl_mutex still guards the
// registry it reads paths from).
static uint8_t *g_pixel_repl_read_buf;
static size_t   g_pixel_repl_read_buf_cap;

static uint8_t *pixel_repl_read_scratch(size_t needed) {
    if (needed > g_pixel_repl_read_buf_cap) {
        uint8_t *grown = (uint8_t *) realloc(g_pixel_repl_read_buf, needed);
        if (!grown) return NULL;
        g_pixel_repl_read_buf = grown;
        g_pixel_repl_read_buf_cap = needed;
    }
    return g_pixel_repl_read_buf;
}

// Fills `dst` (width/2 * height/2 RGBA texels, tightly packed) from `src`
// (width * height RGBA texels, tightly packed -- true for RGBA/
// UNSIGNED_BYTE regardless of GL_UNPACK_ALIGNMENT since 4-byte texels are
// always 4-byte-row-aligned).
static void pixel_decimate_rgba(const uint8_t *src, GLsizei width, GLsizei height,
                                 uint8_t *dst) {
    const uint32_t *src32 = (const uint32_t *) src;
    uint32_t *dst32 = (uint32_t *) dst;
    GLsizei out_w = width / 2;
    GLsizei out_h = height / 2;
    for (GLsizei y = 0; y < out_h; y++) {
        const uint32_t *row0 = src32 + (size_t) (2 * y) * width;
        const uint32_t *row1 = src32 + (size_t) (2 * y + 1) * width;
        uint32_t *out_row = dst32 + (size_t) y * out_w;
        for (GLsizei x = 0; x < out_w; x++) {
            uint32_t block[4] = { row0[2 * x], row0[2 * x + 1], row1[2 * x], row1[2 * x + 1] };
            out_row[x] = pixel_decimate_pick(block);
        }
    }
}

// Rate-limited logging for decimated uploads, same style/budget as the
// existing texImage2D size log above: first 40 calls logged unconditionally,
// then dedup'd per distinct (width,height).
static uint32_t g_pixel_decimate_calls;
#define PIXEL_DECIMATE_SEEN_MAX 64
typedef struct { GLsizei width, height; } pixel_decimate_seen_t;
static pixel_decimate_seen_t g_pixel_decimate_seen[PIXEL_DECIMATE_SEEN_MAX];
static int g_pixel_decimate_seen_count;

static void pixel_decimate_log_once(GLsizei width, GLsizei height) {
    g_pixel_decimate_calls++;
    if (g_pixel_decimate_calls <= 40) {
        LOGI("pixel-gfx: decimated %dx%d -> %dx%d", width, height, width / 2, height / 2);
        return;
    }
    for (int i = 0; i < g_pixel_decimate_seen_count; i++) {
        if (g_pixel_decimate_seen[i].width == width && g_pixel_decimate_seen[i].height == height) {
            return;
        }
    }
    if (g_pixel_decimate_seen_count < PIXEL_DECIMATE_SEEN_MAX) {
        g_pixel_decimate_seen[g_pixel_decimate_seen_count].width = width;
        g_pixel_decimate_seen[g_pixel_decimate_seen_count].height = height;
        g_pixel_decimate_seen_count++;
    }
    LOGI("pixel-gfx: decimated %dx%d -> %dx%d", width, height, width / 2, height / 2);
}

// ---------------------------------------------------------------------------
// Pixel graphics, mechanism 5: user-local texture replacement.
//
// GOT-patches cocos2d::TextureCache::addImage(const std::string&) and
// ctr::ResourceManager::createTexture(const std::string&) -- both take just
// an asset path (but with DIFFERENT signatures: addImage is a member, taking
// (this, const std::string*), while createTexture is static, taking
// (const std::string*) alone -- see the note on p_real_createTexture below)
// and both have R_AARCH64_JUMP_SLOT
// relocations in libchrono.so (verified with `readelf -r -W`; addImage's
// other overload and createTexture's Image*-taking overload also have slots
// but don't carry a filename by themselves, so they're not hooked). Texture
// upload happens synchronously inside these calls (-> initWithImage ->
// glTexImage2D), so the hook here just records which asset path is "in
// flight" in g_pending_tex_path; hooked_glTexImage2D (mechanism 3, below)
// consults it to decide whether to substitute a user-registered replacement
// image for the upload.
//
// The replacement registry itself (g_tex_repl[]) is disk-backed: entries
// hold only name/size/fingerprints/path, never pixels. It's populated from
// Java via nativeLoadTextureReplacementIndex, which parses a small text
// index (<filesDir>/orig_art_cache/index.txt) built by
// com.kalenjohnson.chronoduo.OrigArtCache#refresh from
// <externalFilesDir|filesDir>/orig_art/*.png at boot (and from the
// pixel-graphics settings toggle) -- see AppActivity.scanOrigArtReplacements.
// On a match, hooked_glTexImage2D freads the matched entry's "<name>.rgbz"
// file -- a 16-byte header {"RGBZ", u32 LE w, u32 LE h, u32 LE rawLen}
// followed by a zlib (RFC 1950) stream of the tightly packed premultiplied
// RGBA8 bytes (w*h*4 == rawLen) -- into a compressed-read buffer, validates
// the header, and inflates (zlib's uncompress()) straight into the
// decimation scratch buffer before uploading that -- nothing is held
// decoded in RAM between matches, and on any read/header/inflate failure
// this falls through to uploading the game's own (unreplaced) pixels. This
// keeps steady-state native RAM to two scratch buffers (compressed read +
// decoded) regardless of how many sheets (up to TEX_REPL_MAX) are
// registered, instead of holding all of them malloc'd and decoded at once.
// ---------------------------------------------------------------------------

#define PIXEL_SYM_ADDIMAGE \
    "_ZN7cocos2d12TextureCache8addImageERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE"
#define PIXEL_SYM_CREATETEXTURE \
    "_ZN3ctr15ResourceManager13createTextureERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE"

static uintptr_t *g_pixel_addimage_slot;
static uintptr_t  g_pixel_addimage_orig;
static int        g_pixel_addimage_orig_saved;
static uintptr_t *g_pixel_createtex_slot;
static uintptr_t  g_pixel_createtex_orig;
static int        g_pixel_createtex_orig_saved;

static void *(*p_real_addImage)(void *self, const void *stdstring);
// NOTE the asymmetry, verified in the disassembly and NOT cosmetic:
// TextureCache::addImage @ 0x93e518 is an ordinary member (x0 = this,
// x1 = the std::string), but ctr::ResourceManager::createTexture @ 0x5be3bc
// is STATIC -- x0 IS the std::string (0x5be3d4 `mov x19, x0`, then 0x5be3ec
// `mov x0, x19` straight into the two-arg overload). Declaring it with a
// leading `self` and reading the string from x1 read whatever junk happened
// to be in x1: g_pending_tex_path then stayed EMPTY for every createTexture
// load, which is exactly why the field chip sheets' path-keyed replacement
// never fired and why the "no asset path in flight" alarm did.
static void *(*p_real_createTexture)(const void *stdstring);

// Basename (e.g. "c000_0.png") and full path of the asset currently being
// loaded, valid only for the duration of the addImage/createTexture call
// that's in flight -- set on entry, cleared on return. GL thread only (both
// hooked functions and glTexImage2D itself only ever run there).
static char g_pending_tex_path[256];
static char g_pending_tex_path_full[256];

static void pixel_set_pending_tex_path(const char *full) {
    if (!full || !full[0]) { g_pending_tex_path[0] = 0; g_pending_tex_path_full[0] = 0; return; }
    strncpy(g_pending_tex_path_full, full, sizeof(g_pending_tex_path_full) - 1);
    g_pending_tex_path_full[sizeof(g_pending_tex_path_full) - 1] = 0;
    const char *slash = strrchr(full, '/');
    const char *base = slash ? slash + 1 : full;
    strncpy(g_pending_tex_path, base, sizeof(g_pending_tex_path) - 1);
    g_pending_tex_path[sizeof(g_pending_tex_path) - 1] = 0;
}

static void pixel_clear_pending_tex_path(void) {
    g_pending_tex_path[0] = 0;
    g_pending_tex_path_full[0] = 0;
}

static void *hooked_addImage(void *self, const void *stdstring) {
    char buf[256];
    pixel_set_pending_tex_path(sso_cstr((void *) stdstring, buf, sizeof(buf)));
    void *ret = p_real_addImage ? p_real_addImage(self, stdstring) : NULL;
    pixel_clear_pending_tex_path();
    return ret;
}

static void *hooked_createTexture(const void *stdstring) {
    char buf[256];
    pixel_set_pending_tex_path(sso_cstr((void *) stdstring, buf, sizeof(buf)));
    void *ret = p_real_createTexture ? p_real_createTexture(stdstring) : NULL;
    pixel_clear_pending_tex_path();
    return ret;
}

// ---------------------------------------------------------------------------
// Pixel graphics, mechanism 7: FILE-LEVEL asset substitution at the game's own
// archive reader -- the mechanism the field chip sheets actually need.
//
// Mechanism 5 substitutes pixels at glTexImage2D, keyed on the asset path
// parked by the addImage/createTexture hooks. For the field `mapchip` sheets
// that never fired -- no `replaced mapchip_` line ever appeared on device,
// while the one-shot "512x512 upload with no asset path in flight" alarm did.
// The cause turned out to be OUR bug, not the game's: createTexture is a
// STATIC member, so the path was being read from the wrong register and
// g_pending_tex_path stayed empty (see the note on p_real_createTexture
// above). That is fixed, and the GL swap would very likely work now --
// MapTable::drawFrontChip @ 0x56bdac samples the uploaded Texture2D directly.
//
// The chip sheets are still moved one layer lower, before the PNG is ever
// decoded, because that layer is strictly more general and has far fewer ways
// to be silently inert: no fingerprint, no .rgbz, no agreement with the upload
// on size or pixel format, every consumer of the decoded image covered, and
// the same hook available for .dat/.bin assets later:
//
//   ctr::ResourceManager::getData(const std::string& path, int* outLen)
//       body 0x5be02c   PLT stub 0xb42b80   GOT slot base+0xbcd038
//
// is the single choke point every asset read in this game passes through:
//
//   * it is a *static* member -- x0 is the std::string*, x1 the out-length --
//     and returns the decompressed bytes in x0;
//   * it first tries DetchmanResource::LoadFileEntry (the ARC1 archive in
//     resources.bin: XOR-descramble with the LCG seed
//     `(base + fileOffset) * 0x41c64e6d + 0x3039`, 4-byte big-endian raw size,
//     then ZipUtils::inflateMemory), and falls back to
//     getMainBundlePath() + path -> ResourceManager::readFile ->
//     FileUtils::getDataFromFile. Hooking getData covers BOTH; hooking
//     LoadFileEntry would miss the filesystem fallback;
//   * ResourceData::ResourceData(const std::string&) @ 0x5bdfc4 (149 call
//     sites -- every .dat/.bin read in the game) is a thin wrapper over it,
//     and ctr::ResourceManager::createTexture(path) @ 0x5be3bc reaches it via
//     createTexture(path, Image*) @ 0x5be450, which does
//     `getData -> Image::initWithImageData(bytes, len) -> free(bytes)`;
//   * `grep -cE "bl[[:space:]]+0x5be02c\b"` over the full disassembly is 0 --
//     there is no direct-BL bypass, every call goes through the one PLT stub,
//     so pixel_find_jump_slot's GOT patch sees all of them;
//   * OWNERSHIP: the returned buffer is malloc'd (ZipUtils::inflateMemory uses
//     malloc/realloc) and freed by the caller with plain free() --
//     ResourceData::~ResourceData @ 0x5be118 is `ldr x0,[x0]; b free@plt`, and
//     createTexture does `bl initWithImageData; mov x0,x20; bl free@plt` at
//     0x5be494. A substitute buffer must therefore come from malloc(), never
//     new[] and never a shared scratch buffer.
//
// The registry is a flat list of (basename -> absolute replacement path)
// registered from Java by nativeRegisterFileSubstitutions (the ~504 rebuilt
// `<filesDir>/orig_art/mapchip_<a>_<b>_<page>.png` pages). On a basename hit
// the hook reads that file whole into a fresh malloc() and returns it in place
// of the archive entry, so the game decodes OUR PNG -- which fixes every
// consumer at once (GL upload, sprite draw, CPU blit) instead of just the
// upload. The bytes are served exactly as they sit on disk: this is UPSTREAM
// of cocos2d-x's premultiply step, unlike the .rgbz files mechanism 5 uploads,
// which are premultiplied on purpose. Never premultiply here.
//
// Gated on the pixel-graphics pref (g_file_subst_enabled, set by
// nativeSetPixelGraphics) -- with it off, every call forwards untouched.
// ---------------------------------------------------------------------------

#define PIXEL_SYM_GETDATA \
    "_ZN3ctr15ResourceManager7getDataERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEPi"

static uintptr_t *g_pixel_getdata_slot;
static uintptr_t  g_pixel_getdata_orig;
static int        g_pixel_getdata_orig_saved;
static unsigned char *(*p_real_getData)(const void *stdstring, int *out_len);

#define FILE_SUBST_MAX      1024
#define FILE_SUBST_NAME_MAX 40
#define FILE_SUBST_PATH_MAX 300
typedef struct {
    char name[FILE_SUBST_NAME_MAX]; // asset basename, e.g. "mapchip_0_117_0.png"
    char path[FILE_SUBST_PATH_MAX]; // absolute path of the replacement file
    int  logged;                    // one "substituted" log line per entry
} file_subst_t;
static file_subst_t    g_file_subst[FILE_SUBST_MAX];
static int             g_file_subst_count;
static pthread_mutex_t g_file_subst_mutex = PTHREAD_MUTEX_INITIALIZER;
static int             g_file_subst_enabled;   // pixel-graphics pref
static uint32_t        g_file_subst_hits;      // reads actually substituted
static uint32_t        g_file_subst_misses;    // matched a name but the file failed to load

// Reads `path` whole into a fresh malloc() buffer (the ownership contract
// getData's callers expect -- they free() it). Returns NULL on any failure,
// leaving *out_len untouched.
static unsigned char *file_subst_read_all(const char *path, int *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char *buf = NULL;
    long size = 0;
    if (fseek(f, 0, SEEK_END) == 0) {
        size = ftell(f);
        if (size > 0 && size < 64 * 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
            buf = (unsigned char *) malloc((size_t) size);
            if (buf && fread(buf, 1, (size_t) size, f) != (size_t) size) {
                free(buf);
                buf = NULL;
            }
        }
    }
    fclose(f);
    if (buf) *out_len = (int) size;
    return buf;
}

// ---------------------------------------------------------------------------
// Mod loader: a second, independent substitution table layered onto the same
// getData choke point above. Two things set it apart from the orig_art
// registry (g_file_subst[]) above:
//
//   * it matches on the FULL archive path (e.g. "Localize/en/msg/tech.txt"),
//     not just the basename -- a mod tree mirrors the archive layout exactly,
//     so a name collision between e.g. two different "tech.txt" files under
//     different Localize/<lang>/msg/ dirs must not cross-substitute;
//   * it is never gated on g_file_subst_enabled (the Pixel graphics pref) --
//     mods apply regardless of that toggle.
//
// Sized dynamically from whatever nativeRegisterModSubstitutions is handed
// (a mod pack can be a few files or several thousand), as an open-addressing
// hash table keyed by the normalized archive path: a linear scan over
// thousands of strcmp per asset read would be needless when getData is only
// called per asset load (not per frame). No tombstones/deletions are needed
// since a registration always rebuilds the whole table from scratch (the
// "clears then sets" contract), so an empty slot reliably terminates a probe
// chain.
// ---------------------------------------------------------------------------

#define MOD_SUBST_KEY_MAX  220
#define MOD_SUBST_PATH_MAX 300
typedef struct {
    char key[MOD_SUBST_KEY_MAX];   // normalized full archive path
    char path[MOD_SUBST_PATH_MAX]; // absolute path of the replacement file
    int  used;
    int  logged;                   // one "substituted" log line per entry
} mod_subst_t;

static mod_subst_t    *g_mod_subst;        // malloc'd open-addressing table, power-of-two size
static int              g_mod_subst_cap;    // g_mod_subst's capacity (slot count)
static int              g_mod_subst_count;  // entries actually stored
static pthread_mutex_t  g_mod_subst_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t         g_mod_subst_hits;
static uint32_t         g_mod_subst_misses;

// Strips a single leading "./" and then any number of leading "/" from an
// archive path -- pointer bump only, never copies -- so "./Game/x.png",
// "/Game/x.png" and "Game/x.png" all normalize to the same key. Must be
// applied identically at registration (to the stored key) and at lookup (to
// the path getData is asked for), or every mod entry silently misses.
static const char *normalize_archive_path(const char *p) {
    if (p[0] == '.' && p[1] == '/') p += 2;
    while (p[0] == '/') p += 1;
    return p;
}

static uint32_t mod_subst_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h ^= (unsigned char) *s;
        h *= 16777619u;
    }
    return h;
}

static int next_pow2_at_least(int n) {
    int p = 64;
    while (p < n) p <<= 1;
    return p;
}

// Read-side probe: returns the matching slot or NULL. Caller must hold
// g_mod_subst_mutex.
static mod_subst_t *mod_subst_find(const char *key) {
    int cap = g_mod_subst_cap;
    if (cap == 0 || !g_mod_subst) return NULL;
    uint32_t h = mod_subst_hash(key);
    int idx = (int) (h & (uint32_t) (cap - 1));
    for (int probe = 0; probe < cap; probe++) {
        mod_subst_t *slot = &g_mod_subst[idx];
        if (!slot->used) return NULL; // empty slot terminates the probe chain
        if (strcmp(slot->key, key) == 0) return slot;
        idx = (idx + 1) & (cap - 1);
    }
    return NULL;
}

// Insert-side probe used only while building a fresh table during
// registration (table is otherwise untouched by concurrent readers, since
// it isn't published into g_mod_subst until the build finishes).
static void mod_subst_insert(mod_subst_t *table, int cap, const char *key, const char *path) {
    uint32_t h = mod_subst_hash(key);
    int idx = (int) (h & (uint32_t) (cap - 1));
    for (int probe = 0; probe < cap; probe++) {
        mod_subst_t *slot = &table[idx];
        if (!slot->used) {
            slot->used = 1;
            strncpy(slot->key, key, sizeof(slot->key) - 1);
            strncpy(slot->path, path, sizeof(slot->path) - 1);
            slot->logged = 0;
            return;
        }
        if (strcmp(slot->key, key) == 0) {
            // Duplicate key within one registration call: last one wins.
            strncpy(slot->path, path, sizeof(slot->path) - 1);
            return;
        }
        idx = (idx + 1) & (cap - 1);
    }
    // Table full -- can't happen given the 2x-headroom sizing in
    // nativeRegisterModSubstitutions, but drop silently rather than overrun.
}

static unsigned char *hooked_getData(const void *stdstring, int *out_len) {
    if (stdstring && out_len
            && (g_mod_subst_count > 0 || (g_file_subst_enabled && g_file_subst_count > 0))) {
        char sbuf[512];
        const char *full = sso_cstr((void *) stdstring, sbuf, sizeof(sbuf));
        if (full && full[0]) {
            const char *slash = strrchr(full, '/');
            const char *base = slash ? slash + 1 : full;
            const char *norm_full = normalize_archive_path(full);
            // Everything needed from either registry -- the path, and
            // whether this entry has logged yet -- is copied out under that
            // registry's own mutex, and the `logged` flag is claimed there
            // too, so nothing dereferences a registry slot afterwards: a
            // concurrent re-registration (the settings toggle, or a mod
            // import/toggle) rewrites the table wholesale and would
            // otherwise invalidate a held pointer.
            char path[MOD_SUBST_PATH_MAX > FILE_SUBST_PATH_MAX ? MOD_SUBST_PATH_MAX : FILE_SUBST_PATH_MAX];
            int hit = 0, want_log = 0, is_mod = 0;
            path[0] = 0;

            // Mods match on the full archive path and are checked FIRST, so
            // a mod can override an orig_art sheet -- and they are never
            // gated on g_file_subst_enabled.
            if (g_mod_subst_count > 0) {
                pthread_mutex_lock(&g_mod_subst_mutex);
                mod_subst_t *slot = mod_subst_find(norm_full);
                if (slot) {
                    hit = 1;
                    is_mod = 1;
                    want_log = !slot->logged;
                    slot->logged = 1;
                    strncpy(path, slot->path, sizeof(path) - 1);
                    path[sizeof(path) - 1] = 0;
                }
                pthread_mutex_unlock(&g_mod_subst_mutex);
            }

            // orig_art matches on the basename only, and only while the
            // Pixel graphics pref is on -- unchanged from before mods
            // existed.
            if (!hit && g_file_subst_enabled && g_file_subst_count > 0) {
                pthread_mutex_lock(&g_file_subst_mutex);
                for (int i = 0; i < g_file_subst_count; i++) {
                    if (strcmp(g_file_subst[i].name, base) == 0) {
                        hit = 1;
                        want_log = !g_file_subst[i].logged;
                        g_file_subst[i].logged = 1;
                        strncpy(path, g_file_subst[i].path, sizeof(path) - 1);
                        path[sizeof(path) - 1] = 0;
                        break;
                    }
                }
                pthread_mutex_unlock(&g_file_subst_mutex);
            }

            if (hit) {
                // File IO deliberately outside the registry mutex: getData runs
                // on whichever thread is loading (not necessarily the GL one),
                // and holding a lock across a read would serialise them.
                int len = 0;
                unsigned char *bytes = file_subst_read_all(path, &len);
                if (bytes) {
                    if (is_mod) g_mod_subst_hits++; else g_file_subst_hits++;
                    if (want_log) {
                        LOGI("%s: substituted %s (%d bytes) from %s",
                             is_mod ? "mods" : "pixel-gfx", is_mod ? norm_full : base, len, path);
                    }
                    *out_len = len;
                    return bytes;
                }
                if (is_mod) g_mod_subst_misses++; else g_file_subst_misses++;
                if (want_log) {
                    LOGE("%s: substitution %s: cannot read %s (errno=%d) -- using original",
                         is_mod ? "mods" : "pixel-gfx", is_mod ? norm_full : base, path, errno);
                }
            }
        }
    }
    return p_real_getData ? p_real_getData(stdstring, out_len) : NULL;
}

// Replacement registry: up to TEX_REPL_MAX disk-backed entries, keyed by the
// asset basename (e.g. "c000_0.png") that g_pending_tex_path is set to when
// the game loads it. Loaded wholesale by nativeLoadTextureReplacementIndex
// (Java, background thread, at boot and from the settings toggle); consulted
// by hooked_glTexImage2D (GL thread), which freads rgba_path on a match.
// Guarded by g_tex_repl_mutex since loading and consultation run on
// different threads. Entries never hold decoded pixels -- see the mechanism
// 5 comment block above.
// 629 character sheets + ~504 field chip sheet pages ~= 1133 entries with
// both pipelines built, so this cap has roughly 2x of headroom left.
#define TEX_REPL_MAX 2048
#define TEX_REPL_NAME_MAX 32
#define TEX_REPL_CAND_MAX 16
typedef struct {
    char     name[TEX_REPL_NAME_MAX];
    int      w, h;
    uint64_t alpha_fp;       // FNV-1a over a 64x64 alpha-channel sample grid of the ORIGINAL asset (see tex_fingerprint); 0 with red_fp == 0 means PATH-ONLY (never fingerprint-matched)
    uint64_t red_fp;         // same grid, red channel -- tiebreaker when alpha_fp collides across entries
    char     rgba_path[300]; // "<rgbaDir>/<name>.rgbz", RGBZ-header + zlib-compressed PREMULTIPLIED RGBA8888, w*h*4 bytes raw
    int      replaced_logged;
    int      mismatch_logged;
} tex_replacement_t;
static tex_replacement_t g_tex_repl[TEX_REPL_MAX];
static int              g_tex_repl_count;
static pthread_mutex_t  g_tex_repl_mutex = PTHREAD_MUTEX_INITIALIZER;

// Content-fingerprint match (mechanism 5b): some uploads (observed live for
// the character sheets, Game/chara/png/c000_0.png 512x512 and c000_1.png
// 512x416) go through neither TextureCache::addImage nor
// ResourceManager::createTexture, so g_pending_tex_path is never set for
// them and the path-based match above always misses. For those, match by
// content instead: hash a fixed 64x64 grid of samples from the live upload's
// alpha channel (premultiplication doesn't touch alpha, so this hash is
// stable regardless of how the game's premultiply/swizzle step treats
// color) and compare against the same hash computed (in Java,
// AppActivity#fingerprint) over the ORIGINAL asset extracted from
// resources.bin. A second FNV-1a hash over the same grid's red channel
// breaks ties when more than one registered entry shares an alpha hash.
//
// Sampling formula (must stay bit-identical to the Java side): for a WxH
// image, for i,j in 0..63 (4096 samples), x = (i*w)/64, y = (j*h)/64
// (integer/floor division), sample pixel (x,y). Hash is 64-bit FNV-1a,
// seeded with w then h (as big-endian bytes) before the sample bytes, so
// two same-content-but-different-size buffers still hash differently.
#define FNV64_OFFSET 0xcbf29ce484222325ULL
#define FNV64_PRIME  0x100000001b3ULL

static inline uint64_t fnv1a_byte(uint64_t h, uint8_t b) {
    h ^= b;
    h *= FNV64_PRIME;
    return h;
}

static inline uint64_t fnv1a_u32(uint64_t h, uint32_t v) {
    h = fnv1a_byte(h, (uint8_t) ((v >> 24) & 0xff));
    h = fnv1a_byte(h, (uint8_t) ((v >> 16) & 0xff));
    h = fnv1a_byte(h, (uint8_t) ((v >> 8) & 0xff));
    h = fnv1a_byte(h, (uint8_t) (v & 0xff));
    return h;
}

// Computes (alpha_fp, red_fp) over `rgba` (tightly packed RGBA8888, w*h*4
// bytes) per the sampling formula above. Cheap: 4096 grid samples, 2 byte
// reads each -- only call when the upload's size matches at least one
// registered replacement (see hooked_glTexImage2D).
static void tex_fingerprint(const uint8_t *rgba, int w, int h,
                             uint64_t *out_alpha_fp, uint64_t *out_red_fp) {
    uint64_t ah = FNV64_OFFSET, rh = FNV64_OFFSET;
    ah = fnv1a_u32(ah, (uint32_t) w);
    ah = fnv1a_u32(ah, (uint32_t) h);
    rh = fnv1a_u32(rh, (uint32_t) w);
    rh = fnv1a_u32(rh, (uint32_t) h);
    for (int i = 0; i < 64; i++) {
        int x = (i * w) / 64;
        for (int j = 0; j < 64; j++) {
            int y = (j * h) / 64;
            const uint8_t *p = rgba + ((size_t) y * (size_t) w + (size_t) x) * 4;
            ah = fnv1a_byte(ah, p[3]); // alpha
            rh = fnv1a_byte(rh, p[0]); // red
        }
    }
    *out_alpha_fp = ah;
    *out_red_fp = rh;
}

// Loads and inflates one ".rgbz" replacement file (see the mechanism 5
// comment block above for the on-disk format) into `out` (must be exactly
// `out_len` == width*height*4 bytes, i.e. the caller's pixel_decimate_scratch
// buffer). Reads the whole compressed file into pixel_repl_read_scratch
// first (its size isn't known up front), validates the 16-byte RGBZ header
// against `expect_w`/`expect_h`/`out_len`, then inflates via zlib's
// uncompress(). On any failure (open/stat/read/header/inflate) returns 0
// and leaves a short reason in `err` (for the caller's one-shot mismatch
// log); on success returns 1 and sets `*out_inflate_ms` to just the
// uncompress() wall time. GL-thread-only, like every other mechanism-5
// helper.
static int pixel_repl_load_rgbz(const char *path, int expect_w, int expect_h,
                                 uint8_t *out, size_t out_len,
                                 double *out_inflate_ms, char *err, size_t err_len) {
    FILE *rf = fopen(path, "rb");
    if (!rf) {
        snprintf(err, err_len, "open failed (errno=%d)", errno);
        return 0;
    }
    if (fseek(rf, 0, SEEK_END) != 0) {
        snprintf(err, err_len, "fseek(END) failed");
        fclose(rf);
        return 0;
    }
    long file_size = ftell(rf);
    if (file_size < 16 || fseek(rf, 0, SEEK_SET) != 0) {
        snprintf(err, err_len, "bad file size %ld", file_size);
        fclose(rf);
        return 0;
    }

    uint8_t *raw = pixel_repl_read_scratch((size_t) file_size);
    if (!raw) {
        snprintf(err, err_len, "OOM reading %ld bytes", file_size);
        fclose(rf);
        return 0;
    }
    size_t rd = fread(raw, 1, (size_t) file_size, rf);
    fclose(rf);
    if (rd != (size_t) file_size) {
        snprintf(err, err_len, "short read %zu/%ld", rd, file_size);
        return 0;
    }

    if (memcmp(raw, "RGBZ", 4) != 0) {
        snprintf(err, err_len, "bad magic");
        return 0;
    }
    uint32_t hdr_w = (uint32_t) raw[4] | ((uint32_t) raw[5] << 8) |
                     ((uint32_t) raw[6] << 16) | ((uint32_t) raw[7] << 24);
    uint32_t hdr_h = (uint32_t) raw[8] | ((uint32_t) raw[9] << 8) |
                     ((uint32_t) raw[10] << 16) | ((uint32_t) raw[11] << 24);
    uint32_t raw_len = (uint32_t) raw[12] | ((uint32_t) raw[13] << 8) |
                        ((uint32_t) raw[14] << 16) | ((uint32_t) raw[15] << 24);
    if (hdr_w != (uint32_t) expect_w || hdr_h != (uint32_t) expect_h ||
        raw_len != (uint32_t) out_len) {
        snprintf(err, err_len, "header %ux%u/%u mismatches expected %dx%d/%zu",
                 hdr_w, hdr_h, raw_len, expect_w, expect_h, out_len);
        return 0;
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uLongf dest_len = (uLongf) out_len;
    int zret = uncompress(out, &dest_len, raw + 16, (uLong) file_size - 16);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    *out_inflate_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;

    if (zret != Z_OK || dest_len != (uLongf) out_len) {
        snprintf(err, err_len, "uncompress failed (zret=%d, got=%lu/%zu)",
                 zret, (unsigned long) dest_len, out_len);
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Pixel graphics, mechanism 6 (diagnostic only): PROBE the filter state of
// ENGINE-GENERATED textures, right after their glTexImage2D.
//
// This started as the intended fix for the soft-looking FIELD GROUND layer.
// Static RE says there is nothing there to fix, and that is the finding:
//
//   * [RETRACTED 2026-09-04 -- see NOTES.md "RESOLVED" and REPORT.md 8a. The
//     field background IS the smoothed mapchip sheets: MapTable::Expansion @
//     0x568af0 is never called (no PLT stub, no JUMP_SLOT), and the ground is
//     blitted one 16x16-point sprite per metatile from the sheet Texture2D at
//     MapTable+0x98 by MapTable::drawFrontChip @ 0x56bdac. The filtering
//     evidence in the rest of this block still stands; only this bullet's
//     conclusion about which texture reaches the screen was wrong.]
//     ExpansionExt @ 0x569c28 CPU-composites a power-of-two-padded 1x
//     RGBA8888 buffer whose RED channel is an 8-bit palette index
//     (MapTable::writeChip @ 0x56b5f0), hands it to Texture2D::initWithData
//     @ 0x568e78, and it is drawn through
//     Shaders/ShaderDrawPalettedTexture.fsh (one index tap + one palette tap);
//   * immediately after that initWithData, 0x568e84-0x568f00 loads the 16-byte
//     constant at 0x374f60 -- {0x2600, 0x2600, 0x812F, 0x812F} =
//     {GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE} -- and
//     passes it to Texture2D::setTexParameters. (The conditional
//     mov w8,#0x2901 = GL_REPEAT nearby writes only the two WRAP fields, at
//     [x29,#-0x58]/[x29,#-0x54].) So the index texture is already NEAREST;
//   * the palette texture (ctr::ResourceManager::createPaletteTexture @
//     0x5be520) ends with setAliasTexParameters @ 0x5be7e8, and every
//     RenderTexture (RenderTexture::initWithWidthAndHeight @ 0x895f38, 19 of
//     them from FieldMap::makeField @ 0x57520c) does the same -- all NEAREST;
//   * Texture2D::initWithMipmaps @ 0x936b8c always sets MIN/MAG explicitly, so
//     no texture in this engine ever falls back to the GLES defaults
//     (MIN = NEAREST_MIPMAP_LINEAR, MAG = LINEAR), and cocos2d-x is statically
//     linked into libchrono.so with glTexParameteri a real JUMP_SLOT import,
//     so mechanism 2's GOT patch really did see every one of those calls.
//
// Which is exactly why mechanisms 1 and 2 "changed nothing": they were
// no-ops on this path. There is a further geometric effect on top (which is
// NOT the ground blur -- that is the sheets' baked-in smoothing, see the
// retraction above): AppDelegate::applicationDidFinishLaunching @ 0x6417f0 picks a
// 568x320-point design resolution (the Size constant written at 0x641c34)
// with Director::setContentScaleFactor(2.0f) @ 0x641afc and NO_BORDER, so on
// a 1920x1080 panel one source texel covers 1920/568 = 3.380 screen pixels.
// NEAREST at a non-integer 3.38x gives blocks that alternate between 3 and 4
// pixels wide, which reads as softness without any filter being involved.
// (Confirmed on a device screenshot: horizontal run lengths over the ground,
// the front chips and the character sprite are the same 3/4-px distribution --
// a LINEAR-sampled region would show almost no equal neighbours at all.)
// Fixing that properly means changing the design resolution so the scale is
// an integer, which shrinks or grows the visible play area -- a
// gameplay-visible trade, deliberately not made here.
//
// What remains is worth keeping and cheap, but it is a PROBE, not a patch:
// after the real glTexImage2D returns, the texture just uploaded is still
// bound to the active unit, so this reads back its MIN/MAG filters with
// glGetTexParameteriv and LOGs -- once per distinct texture shape -- what it
// found. If any engine-generated texture ever is not NEAREST (something the
// static read above says should not happen), the log names its size instead
// of it being invisible, and the fix can then be made deliberately for that
// specific texture.
//
// It deliberately does NOT write the filter. The static evidence says every
// texture on this path is already NEAREST, so a write would be inert where it
// matters -- while still landing on textures nothing here has reasoned about,
// notably the RenderTextures from FieldMap::makeField / RewriteBg / Scroll /
// drawGate. Forcing NEAREST on a transition buffer that is sampled BELOW 1:1
// trades correct minification for shimmer: a regression bought for nothing.
// If nearest_was_linear ever comes back non-zero, that is the moment to add a
// targeted write, not before.
//
// Scope: only uploads with NO asset path in flight (g_pending_tex_path empty),
// i.e. engine-generated textures -- the field/world index textures, palette
// LUTs and render-target allocations -- and only GL_RGBA ones, which leaves
// cocos2d::FontAtlas's A8/LUMINANCE_ALPHA glyph atlases alone. File-loaded
// sheets keep going through mechanisms 1/2 as before. Gated on the pixel-
// graphics pref (g_pixel_probe_filters), unlike texture replacement.
// ---------------------------------------------------------------------------

static int g_pixel_probe_filters;

#define GL_TEXTURE_2D 0x0DE1

static void (*p_glGetTexParameteriv)(GLenum target, GLenum pname, GLint *params);

// One log line per distinct (width, height, had-pixels) shape so the probe is
// checkable on device without flooding logcat -- grep "pixel-gfx: generated".
#define PIXEL_NEAREST_SEEN_MAX 32
typedef struct { GLsizei width, height; int has_pixels; } pixel_nearest_seen_t;
static pixel_nearest_seen_t g_pixel_nearest_seen[PIXEL_NEAREST_SEEN_MAX];
static int      g_pixel_nearest_seen_count;
static uint32_t g_pixel_nearest_probed;     // generated textures whose filter was read back
static uint32_t g_pixel_nearest_was_linear; // ... of which were NOT already NEAREST

static void pixel_probe_filter_after_upload(GLenum target, GLint level, GLsizei width,
                                              GLsizei height, GLenum format,
                                              const void *pixels, int generated) {
    if (!g_pixel_probe_filters || !generated || level != 0) return;
    if (target != GL_TEXTURE_2D || format != GL_RGBA) return;
    if (!p_glGetTexParameteriv) return;

    GLint had_min = 0, had_mag = 0;
    p_glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &had_min);
    p_glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &had_mag);
    int was_linear = (had_min && had_min != GL_NEAREST) || (had_mag && had_mag != GL_NEAREST);
    if (was_linear) g_pixel_nearest_was_linear++;
    g_pixel_nearest_probed++;

    int has_pixels = pixels != NULL;
    for (int i = 0; i < g_pixel_nearest_seen_count; i++) {
        if (g_pixel_nearest_seen[i].width == width &&
            g_pixel_nearest_seen[i].height == height &&
            g_pixel_nearest_seen[i].has_pixels == has_pixels) {
            return;
        }
    }
    // Table full: stop logging entirely (the palette textures are recreated
    // every frame and would otherwise flood logcat's 256 KiB ring buffer).
    if (g_pixel_nearest_seen_count >= PIXEL_NEAREST_SEEN_MAX) return;
    {
        g_pixel_nearest_seen[g_pixel_nearest_seen_count].width = width;
        g_pixel_nearest_seen[g_pixel_nearest_seen_count].height = height;
        g_pixel_nearest_seen[g_pixel_nearest_seen_count].has_pixels = has_pixels;
        g_pixel_nearest_seen_count++;
    }
    LOGI("pixel-gfx: generated %dx%d RGBA texture (%s, no asset path): min=0x%x mag=0x%x%s",
         width, height, has_pixels ? "with data" : "render-target alloc",
         had_min, had_mag, was_linear ? " <-- NOT NEAREST" : " (NEAREST, as expected)");
}

static void hooked_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                                 GLsizei width, GLsizei height, GLint border,
                                 GLenum format, GLenum type, const void *pixels) {
    // Sampled before anything else: an empty pending path means no
    // addImage/createTexture call is in flight, i.e. this upload is an
    // engine-generated texture (initWithData / RenderTexture) rather than a
    // file-loaded sheet. Both mechanism 5's diagnostics and mechanism 6's
    // filter forcing key off it.
    const int generated = (g_pending_tex_path[0] == 0);
    g_pixel_teximage_calls++;
    if (g_pixel_teximage_calls <= 40) {
        LOGI("pixel-gfx: texImage2D %dx%d fmt=0x%x type=0x%x level=%d data=%d path=%s",
             width, height, (unsigned int) internalformat, type, level, pixels != NULL,
             g_pending_tex_path_full[0] ? g_pending_tex_path_full : "-");
    } else {
        int seen = 0;
        for (int i = 0; i < g_pixel_teximg_seen_count; i++) {
            if (g_pixel_teximg_seen[i].width == width &&
                g_pixel_teximg_seen[i].height == height &&
                g_pixel_teximg_seen[i].internalformat == (GLenum) internalformat) {
                seen = 1;
                break;
            }
        }
        if (!seen && g_pixel_teximg_seen_count < PIXEL_TEXIMG_SEEN_MAX) {
            g_pixel_teximg_seen[g_pixel_teximg_seen_count].width = width;
            g_pixel_teximg_seen[g_pixel_teximg_seen_count].height = height;
            g_pixel_teximg_seen[g_pixel_teximg_seen_count].internalformat =
                (GLenum) internalformat;
            g_pixel_teximg_seen_count++;
            LOGI("pixel-gfx: texImage2D %dx%d fmt=0x%x type=0x%x level=%d",
                 width, height, (unsigned int) internalformat, type, level);
        }
    }
    if (g_pixel_teximage_calls % 200 == 0) {
        LOGI("pixel-gfx: stats texImage2D_calls=%u texParam_rewrites=%u nearest_probed=%u "
             "nearest_was_linear=%u file_subst_registered=%d file_subst_hits=%u "
             "file_subst_misses=%u",
             g_pixel_teximage_calls, g_pixel_texparami_rewrites, g_pixel_nearest_probed,
             g_pixel_nearest_was_linear, g_file_subst_count, g_file_subst_hits,
             g_file_subst_misses);
    }

    // Texture replacement (mechanism 5): if a registered replacement matches
    // this upload -- by asset path (addImage/createTexture hooks above) or,
    // failing that, by content fingerprint (mechanism 5b, for uploads that
    // bypass both hooks) -- upload the replacement's pixels instead of the
    // game's. Independent of g_pixel_decimate -- active whenever anything is
    // registered -- and checked ahead of decimation so a replaced texture is
    // never also decimated. Only for fresh (level 0), real (pixels != NULL)
    // RGBA/UNSIGNED_BYTE uploads, same guard style as decimation below.
    if (level == 0 && pixels != NULL && format == GL_RGBA && type == GL_UNSIGNED_BYTE &&
        g_tex_repl_count > 0) {
        pthread_mutex_lock(&g_tex_repl_mutex);
        tex_replacement_t *r = NULL;
        int via_fingerprint = 0;

        // First attempt: path-based match (original mechanism 5).
        if (g_pending_tex_path[0]) {
            for (int i = 0; i < g_tex_repl_count; i++) {
                if (strcmp(g_tex_repl[i].name, g_pending_tex_path) == 0) { r = &g_tex_repl[i]; break; }
            }
        }

        // Second attempt: content fingerprint (mechanism 5b). Only bother
        // hashing the upload if its size matches at least one registered
        // entry -- keeps this a no-op for the vast majority of uploads.
        if (!r) {
            int size_registered = 0;
            for (int i = 0; i < g_tex_repl_count; i++) {
                // Defensive: an entry with both fingerprints zero can never
                // be identified by content, so it must not make an upload pay
                // for a 4096-sample hash. (Nothing writes such entries now --
                // the field chip sheets that used to are substituted at the
                // file level instead, mechanism 7 -- but a hand-edited
                // index.txt could still produce one.)
                if (g_tex_repl[i].alpha_fp == 0 && g_tex_repl[i].red_fp == 0) continue;
                if (g_tex_repl[i].w == width && g_tex_repl[i].h == height) {
                    size_registered = 1;
                    break;
                }
            }
            if (size_registered) {
                uint64_t alpha_fp, red_fp;
                tex_fingerprint((const uint8_t *) pixels, width, height, &alpha_fp, &red_fp);
                // Static, not stack: with TEX_REPL_MAX at 2048 a
                // tex_replacement_t* array sized to match would be 16KB on
                // the stack. GL-thread-only, so static is safe, and
                // TEX_REPL_CAND_MAX collisions on one (w,h,alpha_fp) triple
                // is already an absurd number of same-sized, same-alpha
                // sheets -- extras are simply not considered.
                static tex_replacement_t *candidates[TEX_REPL_CAND_MAX];
                int ncand = 0;
                for (int i = 0; i < g_tex_repl_count; i++) {
                    if (g_tex_repl[i].alpha_fp == 0 && g_tex_repl[i].red_fp == 0) continue;
                    if (g_tex_repl[i].w == width && g_tex_repl[i].h == height &&
                        g_tex_repl[i].alpha_fp == alpha_fp) {
                        if (ncand < TEX_REPL_CAND_MAX) candidates[ncand++] = &g_tex_repl[i];
                    }
                }
                if (ncand == 1) {
                    r = candidates[0];
                    via_fingerprint = 1;
                } else if (ncand > 1) {
                    for (int i = 0; i < ncand; i++) {
                        if (candidates[i]->red_fp == red_fp) {
                            r = candidates[i];
                            via_fingerprint = 1;
                            break;
                        }
                    }
                }
            }
        }

        if (r) {
            if (r->w == width && r->h == height) {
                size_t needed = (size_t) width * (size_t) height * 4;
                // Reuses g_pixel_decimate_buf (via pixel_decimate_scratch) as
                // the decoded-output buffer, and g_pixel_repl_read_buf (via
                // pixel_repl_read_scratch, inside pixel_repl_load_rgbz) as
                // the compressed-file-read buffer. Safe: this path always
                // either uploads-and-returns or falls through to the normal
                // (non-decimated-replacement) path below without touching
                // the decoded buffer again, so the inflate here and
                // pixel_decimate_rgba's writes below never run on the same
                // buffer contents; both are GL-thread-only besides.
                uint8_t *scratch = pixel_decimate_scratch(needed);
                double inflate_ms = 0.0;
                char err[128] = "";
                int ok = scratch && pixel_repl_load_rgbz(r->rgba_path, width, height,
                                                          scratch, needed, &inflate_ms,
                                                          err, sizeof(err));
                if (ok) {
                    if (p_real_glTexImage2D) {
                        p_real_glTexImage2D(target, level, internalformat, width, height, border,
                                             format, type, scratch);
                    }
                    pixel_probe_filter_after_upload(target, level, width, height, format,
                                                      scratch, generated);
                    if (!r->replaced_logged) {
                        if (via_fingerprint) {
                            LOGI("pixel-gfx: replaced %s by fingerprint (inflate %.2f ms)",
                                 r->name, inflate_ms);
                        } else {
                            LOGI("pixel-gfx: replaced %s %dx%d (inflate %.2f ms)",
                                 r->name, width, height, inflate_ms);
                        }
                        r->replaced_logged = 1;
                    }
                    pthread_mutex_unlock(&g_tex_repl_mutex);
                    return;
                }
                if (!r->mismatch_logged) {
                    LOGE("pixel-gfx: replacement %s: failed to load %s (scratch=%d: %s) "
                         "-- using original",
                         r->name, r->rgba_path, scratch != NULL, scratch ? err : "no scratch buffer");
                    r->mismatch_logged = 1;
                }
                // Falls through to the normal upload path below, using the
                // live `pixels` (not the possibly-partial scratch buffer).
            } else if (!r->mismatch_logged) {
                LOGE("pixel-gfx: replacement %s is %dx%d, upload is %dx%d -- size mismatch, "
                     "using original", r->name, r->w, r->h, width, height);
                r->mismatch_logged = 1;
            }
        }
        pthread_mutex_unlock(&g_tex_repl_mutex);
    }

    // Decimate: keep one texel of every 2x2 block so pre-upscaled ~2x art
    // approximates the original 1x pixel art. Only for fresh (level 0),
    // real (pixels != NULL, so RenderTexture's empty-framebuffer allocation
    // is left alone), plain RGBA/UNSIGNED_BYTE uploads that are large enough
    // to be real art (skip tiny UI textures / 16x1 palettes) and evenly
    // sized (so width/2, height/2 is exact), and not on the exemption list.
    if (g_pixel_decimate && level == 0 && pixels != NULL &&
        format == GL_RGBA && type == GL_UNSIGNED_BYTE &&
        width >= 64 && height >= 64 &&
        (width % 2) == 0 && (height % 2) == 0 &&
        !pixel_decimate_is_exempt(width, height)) {
        GLsizei out_w = width / 2;
        GLsizei out_h = height / 2;
        size_t needed = (size_t) out_w * (size_t) out_h * 4;
        uint8_t *scratch = pixel_decimate_scratch(needed);
        if (scratch) {
            pixel_decimate_rgba((const uint8_t *) pixels, width, height, scratch);
            pixel_decimate_log_once(width, height);
            if (p_real_glTexImage2D) {
                p_real_glTexImage2D(target, level, internalformat, out_w, out_h, border, format,
                                     type, scratch);
            }
            pixel_probe_filter_after_upload(target, level, out_w, out_h, format, scratch,
                                              generated);
            return;
        }
        LOGE("pixel-gfx: decimate scratch alloc failed (%dx%d, %zu bytes) -- uploading full-size",
             width, height, needed);
    }

    if (p_real_glTexImage2D) {
        p_real_glTexImage2D(target, level, internalformat, width, height, border, format,
                             type, pixels);
    }
    pixel_probe_filter_after_upload(target, level, width, height, format, pixels, generated);
}

static void hooked_glGenerateMipmap(GLenum target) {
    g_pixel_genmipmap_calls++;
    if (g_pixel_genmipmap_calls <= 5) {
        LOGI("pixel-gfx: glGenerateMipmap target=0x%x (call #%u)",
             target, g_pixel_genmipmap_calls);
    }
    if (p_real_glGenerateMipmap) p_real_glGenerateMipmap(target);
}

// Patches (enable) or restores (disable) one already-resolved GOT slot,
// mirroring the mprotect dance nativeSetPixelGraphics does for the
// setAntiAliasTexParameters slot. `slot` may be NULL (e.g. libchrono doesn't
// import glTexParameterf at all in some builds) -- silent no-op.
static void pixel_patch_slot(uintptr_t *slot, uintptr_t *orig_value, int *orig_saved,
                              uintptr_t hook_value, int enable) {
    if (!slot) return;
    uintptr_t addr = (uintptr_t) slot;
    long pagesize = sysconf(_SC_PAGESIZE);
    uintptr_t page = addr & ~(uintptr_t) (pagesize - 1);
    int orig_prot = pixel_page_prot_at(addr);
    int restore_prot = (orig_prot >= 0) ? orig_prot : PROT_READ;

    if (mprotect((void *) page, (size_t) pagesize, PROT_READ | PROT_WRITE) != 0) {
        LOGE("pixel-gfx: mprotect(RW) failed on slot %p: %s", (void *) slot, strerror(errno));
        return;
    }
    if (!*orig_saved) {
        *orig_value = *slot;
        *orig_saved = 1;
    }
    *slot = enable ? hook_value : *orig_value;
    if (mprotect((void *) page, (size_t) pagesize, restore_prot) != 0) {
        LOGE("pixel-gfx: mprotect(restore 0x%x) failed on slot %p: %s",
             restore_prot, (void *) slot, strerror(errno));
    }
}

// ---------------------------------------------------------------------------
// Design zoom ("true widescreen"), part 1 of 2: the GLView vtable trampoline,
// the zoom globals and the JNI entry points. Part 2 -- everything that needs
// the scene-graph helpers defined later in this file (per-scene canvas
// switching, the scene-factory hooks, the world-root re-centre, the field
// scroll-limit fix) -- sits just above
// nativeEnforceUiTick; search for "Design zoom, part 2".
//
// How the port lays the game out (libchrono v2.1.5, from disassembly):
//  * AppDelegate::applicationDidFinishLaunching picks a design canvas per
//    device aspect (568x320 points on 16:9) and derives three layout globals
//    from it, once, at boot (0x641a68..0x641ae0):
//      float ctr::x_offset      = (visibleW - 480)/2 + visibleOrigin.x  (44)
//      int   ctr::x_base_offset = 156 - x_offset                        (112)
//      Rect  ctr::gameArea      = (x_offset - 44, ., 568, .)   the 568x320 game rect
//  * The field root node "fieldmap" (FieldMap::makeField @0x57520c, end of
//    the function) and the world root "worldmap" (WorldMap::Init2 @0x6073b0,
//    0x607c98..0x607ce4) are scaled (1.875, 1.6667): ONE UNIT IS ONE SNES
//    PIXEL (not 2x), so a 568x320 canvas shows 303x192 SNES px -- the SNES
//    frame's bottom 32 rows are simply cut off, and the party stands below
//    the screen centre. Both roots sit at x = x_offset; the field root at
//    y = 0, the world root at y = visibleH - 224.
//  * FieldMap::init @0x56d6ec stores the visible height in SNES rows at
//    FieldMap+0x34c (visibleH*192/320: 192 stock); FieldMap::Scroll,
//    setScrollLimit and makeField derive the vertical layout from it, and
//    FieldImpl::CheckInScreen, MsgWindow, BattleMenu, VirtualPad, ctr::
//    SideMask all read x_offset live. The 432x224 RenderTexture windows of
//    makeField sit centred at (128,112) under the field root: they cover
//    root x in [-88, 344] and y in [0, 224].
// So the port is ALREADY parameterised for a wider and taller canvas, on
// two conditions: the canvas must be switched BEFORE a scene is built (a
// scene laid out under one canvas must never be moved to another -- the
// title slid to the top-right when that was tried), and the three layout
// globals must follow the canvas. That is what part 2 does.
//
// Zoom values: the field zoom is capped at 7/6 -- 568*7/6 x 320*7/6 =
// 662.7x373.3 points shows exactly 353x224 SNES px, i.e. the full SNES
// frame plus 16:9's extra width, with the RenderTexture window covering the
// visible area exactly (x [-48.7, 304.7] within [-88, 344], y [0, 224]).
// Anything larger exposes rows below the 224-row window (a black band) and
// is refused by GameState.applyDesignZoomPref. The world map is a scrolling
// window with plenty of margin and takes any zoom; 7/6 there shows 224 rows
// too. Zoom 1.0 for a scene type means "stock canvas" for it.
// ---------------------------------------------------------------------------

#define DESIGNZOOM_SYM_VTABLE "_ZTVN7cocos2d10GLViewImplE"
// vptr = vtable-symbol + 0x10 (skip offset-to-top + RTTI ptr, Itanium ABI);
// setDesignResolutionSize sits at vptr + 0xb8 (verified against both
// GLView's and GLViewImpl's .rela.dyn R_AARCH64_ABS64 entries: GLViewImpl
// doesn't override it, both slots hold 0x8b77b4).
#define DESIGNZOOM_VPTR_HEADER 0x10
#define DESIGNZOOM_SLOT_OFFSET 0xb8
// GLView::getDesignResolutionSize() @0x8b77f8 is `add x0,x0,#0x2c; ret`:
// the live design size (two floats) lives at GLView+0x2c.
#define DESIGNZOOM_DESIGNSIZE_OFFSET 0x2c

typedef void (*designzoom_fn)(void *thiz, float w, float h, int policy);

static uintptr_t     *g_designzoom_slot;        // resolved vtable slot address
static uintptr_t      g_designzoom_orig_value;
static int             g_designzoom_orig_saved;
static designzoom_fn   p_designzoom_real;       // the real setDesignResolutionSize

// Zoom multipliers per scene type (1.0 == stock canvas for that type).
static volatile float g_dz_zoom_world = 1.0f;
static volatile float g_dz_zoom_field = 1.0f;

// Captured from the game's own single boot-time setDesignResolutionSize
// call: the live GLViewImpl and the base (stock) size/policy.
static void   *g_designzoom_thiz;
static float   g_designzoom_base_w;
static float   g_designzoom_base_h;
static int     g_designzoom_base_policy;
static int     g_designzoom_base_captured;

// Current canvas mode: DZ_STOCK / DZ_WORLD / DZ_FIELD (enum in part 2).
// Boot is always stock.
static volatile int g_designzoom_mode = 0;

// Tunable (debug file design_zoom_field.txt, see GameState.applyDesignZoomPref):
// field vertical scroll-limit tweak in SNES rows, added to min.y / max.y
//   after FieldMap::setScrollLimit (part 2) -- default 0.
static volatile float g_dz_field_ylim_lo = 0.0f;
static volatile float g_dz_field_ylim_hi = 0.0f;

static inline int designzoom_enabled(void) {
    return g_dz_zoom_world != 1.0f || g_dz_zoom_field != 1.0f;
}

// Live design size (points) as the GLView holds it; falls back to the base.
static void designzoom_live_size(float *w, float *h) {
    if (g_designzoom_thiz) {
        const float *ds = (const float *) ((const uint8_t *) g_designzoom_thiz
                                           + DESIGNZOOM_DESIGNSIZE_OFFSET);
        *w = ds[0];
        *h = ds[1];
    } else {
        *w = g_designzoom_base_w;
        *h = g_designzoom_base_h;
    }
}

// Part 2 entry points, forward-declared for the JNI functions below and for
// the battle-toggle scan (designzoom_screen_px) that sits between the two
// parts in this file.
static int  designzoom_hooks_install(void);
static void designzoom_set_mode(int mode, const char *why);
static int  designzoom_screen_px(void *node, float *px, float *py);

// Trampoline installed in the vtable slot. cocos2d calls it exactly once,
// at boot, before any scene exists: forward the game's request UNCHANGED
// (boot is always stock) and capture thiz/base/policy for part 2's
// designzoom_set_mode, which re-calls p_designzoom_real directly (never via
// the slot) with a different size.
static void hooked_setDesignResolutionSize(void *thiz, float w, float h, int policy) {
    // Every call that arrives through the slot is the game's own (ours go
    // straight to p_designzoom_real), so the LAST one is the stock canvas.
    // On 16:9 there is exactly one (568x320); on wider screens AppDelegate
    // calls again with the widened canvas (e.g. 755.8x340 on 20:9), and
    // re-applying the first call's size as "stock" pillarboxed the game and
    // left its layout globals pointing at the wider canvas.
    if (!g_designzoom_base_captured || w != g_designzoom_base_w || h != g_designzoom_base_h
            || policy != g_designzoom_base_policy) {
        LOGI("design-zoom: %s base size %.1fx%.1f policy=%d thiz=%p (stock canvas; "
             "world zoom %.4f, field zoom %.4f)",
             g_designzoom_base_captured ? "updated" : "captured",
             (double) w, (double) h, policy, thiz, (double) g_dz_zoom_world,
             (double) g_dz_zoom_field);
    }
    g_designzoom_thiz = thiz;
    g_designzoom_base_w = w;
    g_designzoom_base_h = h;
    g_designzoom_base_policy = policy;
    g_designzoom_base_captured = 1;
    g_designzoom_mode = 0;
    if (p_designzoom_real) p_designzoom_real(thiz, w, h, policy);
}

// Resolves the GLViewImpl vtable slot (once) and installs the trampoline.
static int designzoom_install(void) {
    if (g_designzoom_slot) return 1; // already installed
    void *h = dlopen("libchrono.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) {
        LOGE("design-zoom: libchrono.so not loaded yet");
        return 0;
    }
    void *vtable_sym = dlsym(h, DESIGNZOOM_SYM_VTABLE);
    if (!vtable_sym) {
        LOGE("design-zoom: %s not found", DESIGNZOOM_SYM_VTABLE);
        return 0;
    }
    uintptr_t *slot = (uintptr_t *) ((uint8_t *) vtable_sym
            + DESIGNZOOM_VPTR_HEADER + DESIGNZOOM_SLOT_OFFSET);
    uintptr_t current = *slot;
    if (!current) {
        LOGE("design-zoom: vtable slot at %p reads NULL, refusing to patch", (void *) slot);
        return 0;
    }
    if (current == (uintptr_t) hooked_setDesignResolutionSize) {
        LOGE("design-zoom: slot already points at our trampoline, refusing to re-patch");
        return 0;
    }
    g_designzoom_slot = slot;
    p_designzoom_real = (designzoom_fn) current;
    pixel_patch_slot(g_designzoom_slot, &g_designzoom_orig_value, &g_designzoom_orig_saved,
                      (uintptr_t) hooked_setDesignResolutionSize, 1);
    LOGI("design-zoom: installed at slot %p (real fn %p)", (void *) slot, (void *) current);
    return 1;
}

// See GameState.nativeSetDesignZoom's Javadoc: called once at boot, before
// AppDelegate's single design-size call, from AppActivity.
// onLoadNativeLibraries. Non-positive values are rejected without installing
// anything; (1.0, 1.0) installs the trampoline only (a strict no-op).
JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetDesignZoom(JNIEnv *env, jclass cls,
                                                                jfloat worldZoom,
                                                                jfloat fieldZoom) {
    if (worldZoom <= 0.0f || fieldZoom <= 0.0f) {
        LOGE("design-zoom: ignoring non-positive zoom (world %.3f, field %.3f)",
             (double) worldZoom, (double) fieldZoom);
        return JNI_FALSE;
    }
    g_dz_zoom_world = worldZoom;
    g_dz_zoom_field = fieldZoom;
    if (!designzoom_install()) return JNI_FALSE;
    if (designzoom_enabled() && !designzoom_hooks_install()) {
        LOGE("design-zoom: one or more scene hooks failed to install -- see the lines above; "
             "scenes built under the wrong canvas will be laid out wrong");
    }
    LOGI("design-zoom: world zoom %.4f, field zoom %.4f (takes effect on next app launch)",
         (double) worldZoom, (double) fieldZoom);
    return JNI_TRUE;
}

// Debug tuning for the field's vertical scroll limits (part 2's
// hooked_FieldMap_setScrollLimit): SNES rows added to min.y and max.y.
// Applies to the next map load. Default 0/0.
JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetDesignZoomFieldTune(JNIEnv *env, jclass cls,
                                                                         jfloat ylo, jfloat yhi) {
    g_dz_field_ylim_lo = ylo;
    g_dz_field_ylim_hi = yhi;
    LOGI("design-zoom: field y-limit tune lo=%.2f hi=%.2f", (double) ylo, (double) yhi);
}

// 1 when the battle toggle / list-row coordinates handed to Java are already
// 1920x1080 game-view screen pixels (design zoom active: computed exactly
// from the live canvas by designzoom_screen_px), 0 for the legacy summed-
// position "worldspace" that PartySnapshot's calibrated affine expects.
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetBattleToggleSpace(JNIEnv *env, jclass cls) {
    return designzoom_enabled() ? 1 : 0;
}
// Enables (GL_NEAREST, "pixel graphics") or disables (restores GL_LINEAR,
// the engine's stock default) both redirects: the setAntiAliasTexParameters
// GOT slot (Texture2D helper path) and the glTexParameteri/f GOT slots
// (direct-call/RenderTexture path). Resolves slots on first call and caches
// them; every call after that just flips the already-resolved pointers.
// Must be called before the game's own textures load to have full effect on
// them (already-loaded textures keep whichever filter they were bound with)
// -- see AppActivity.onLoadNativeLibraries, which calls this right after
// libchrono.so is System.load()ed and well before the GL surface's
// nativeInit runs.
JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetPixelGraphics(JNIEnv *env, jclass cls,
                                                                   jboolean enable) {
    if (!g_pixel_got_slot) {
        void *h = dlopen("libchrono.so", RTLD_NOW | RTLD_NOLOAD);
        if (!h) {
            LOGE("pixel-gfx: libchrono.so not loaded yet");
            return JNI_FALSE;
        }
        void *antialias_fn = dlsym(h, PIXEL_SYM_ANTIALIAS);
        void *alias_fn = dlsym(h, PIXEL_SYM_ALIAS);
        if (!antialias_fn || !alias_fn) {
            LOGE("pixel-gfx: symbol resolution failed (antialias=%p alias=%p)",
                 antialias_fn, alias_fn);
            return JNI_FALSE;
        }
        Dl_info info;
        if (!dladdr(antialias_fn, &info) || !info.dli_fbase) {
            LOGE("pixel-gfx: dladdr failed on setAntiAliasTexParameters");
            return JNI_FALSE;
        }
        g_pixel_lib_base = (uint8_t *) info.dli_fbase;
        g_pixel_alias_addr = alias_fn;
        g_pixel_got_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_ANTIALIAS);
        if (!g_pixel_got_slot) return JNI_FALSE;

        // Second mechanism: glTexParameteri/f GOT slots, same base. The real
        // GL entrypoints are resolved via RTLD_DEFAULT first (libGLESv2.so
        // is already loaded into the process by the time this runs, since
        // it's called after System.load("chrono"), which itself links
        // against it); fall back to an explicit dlopen if that ever misses.
        void *gl_h = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
        p_real_glTexParameteri = (void (*)(GLenum, GLenum, GLint))
            dlsym(RTLD_DEFAULT, PIXEL_SYM_TEXPARAMI);
        if (!p_real_glTexParameteri && gl_h) {
            p_real_glTexParameteri = (void (*)(GLenum, GLenum, GLint))
                dlsym(gl_h, PIXEL_SYM_TEXPARAMI);
        }
        p_real_glTexParameterf = (void (*)(GLenum, GLenum, GLfloat))
            dlsym(RTLD_DEFAULT, PIXEL_SYM_TEXPARAMF);
        if (!p_real_glTexParameterf && gl_h) {
            p_real_glTexParameterf = (void (*)(GLenum, GLenum, GLfloat))
                dlsym(gl_h, PIXEL_SYM_TEXPARAMF);
        }
        if (!p_real_glTexParameteri) {
            LOGE("pixel-gfx: real glTexParameteri not resolvable -- skipping tex-param hook");
        } else {
            g_pixel_texpi_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_TEXPARAMI);
        }
        if (!p_real_glTexParameterf) {
            LOGI("pixel-gfx: real glTexParameterf not resolvable -- skipping (may be unused)");
        } else {
            g_pixel_texpf_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_TEXPARAMF);
        }

        // Diagnostic-only hooks: glTexImage2D / glGenerateMipmap. Same
        // resolve-then-walk-PLT approach as the texparam hooks above.
        p_real_glTexImage2D = (void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum,
                                         GLenum, const void *))
            dlsym(RTLD_DEFAULT, PIXEL_SYM_TEXIMAGE2D);
        if (!p_real_glTexImage2D && gl_h) {
            p_real_glTexImage2D = (void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint,
                                             GLenum, GLenum, const void *))
                dlsym(gl_h, PIXEL_SYM_TEXIMAGE2D);
        }
        if (!p_real_glTexImage2D) {
            LOGE("pixel-gfx: real glTexImage2D not resolvable -- skipping diagnostic hook");
        } else {
            g_pixel_teximg_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_TEXIMAGE2D);
            // Installed unconditionally (enable=1, not gated on the `enable`
            // param below): hooked_glTexImage2D is also where texture
            // replacement (mechanism 5) substitutes registered replacement
            // pixels, which must stay active regardless of the pixel-
            // graphics on/off pref -- see the addImage/createTexture hooks
            // below, which feed it g_pending_tex_path. Decimation and the
            // diagnostic logging inside the hook are separately gated by
            // g_pixel_decimate and always-on respectively, so this being
            // unconditional doesn't change their behavior.
            pixel_patch_slot(g_pixel_teximg_slot, &g_pixel_teximg_orig,
                              &g_pixel_teximg_orig_saved, (uintptr_t) hooked_glTexImage2D, 1);
        }

        // Mechanism 6's readback. Never GOT-patched -- just called directly,
        // so a miss only costs the "was min=/mag=" detail in its log line.
        p_glGetTexParameteriv = (void (*)(GLenum, GLenum, GLint *))
            dlsym(RTLD_DEFAULT, "glGetTexParameteriv");
        if (!p_glGetTexParameteriv && gl_h) {
            p_glGetTexParameteriv = (void (*)(GLenum, GLenum, GLint *))
                dlsym(gl_h, "glGetTexParameteriv");
        }

        p_real_glGenerateMipmap = (void (*)(GLenum)) dlsym(RTLD_DEFAULT, PIXEL_SYM_GENMIPMAP);
        if (!p_real_glGenerateMipmap && gl_h) {
            p_real_glGenerateMipmap = (void (*)(GLenum)) dlsym(gl_h, PIXEL_SYM_GENMIPMAP);
        }
        if (!p_real_glGenerateMipmap) {
            LOGI("pixel-gfx: real glGenerateMipmap not resolvable -- skipping diagnostic hook");
        } else {
            g_pixel_genmip_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_GENMIPMAP);
        }

        // Texture replacement hooks (mechanism 5): TextureCache::addImage and
        // ResourceManager::createTexture, both (const std::string&) overloads
        // resolved from libchrono.so itself (h), same convention as the
        // antialias/alias symbols above. Installed unconditionally here --
        // independent of `enable` -- since consulting g_pending_tex_path in
        // hooked_glTexImage2D is a no-op whenever the replacement registry is
        // empty, so leaving these patched in is harmless.
        p_real_addImage = (void *(*)(void *, const void *)) dlsym(h, PIXEL_SYM_ADDIMAGE);
        if (!p_real_addImage) {
            LOGE("pixel-gfx: symbol %s not found -- addImage texture replacement unavailable",
                 PIXEL_SYM_ADDIMAGE);
        } else {
            g_pixel_addimage_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_ADDIMAGE);
            pixel_patch_slot(g_pixel_addimage_slot, &g_pixel_addimage_orig,
                              &g_pixel_addimage_orig_saved, (uintptr_t) hooked_addImage, 1);
        }
        p_real_createTexture = (void *(*)(const void *)) dlsym(h, PIXEL_SYM_CREATETEXTURE);
        if (!p_real_createTexture) {
            LOGI("pixel-gfx: symbol %s not found -- createTexture texture replacement unavailable",
                 PIXEL_SYM_CREATETEXTURE);
        } else {
            g_pixel_createtex_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_CREATETEXTURE);
            pixel_patch_slot(g_pixel_createtex_slot, &g_pixel_createtex_orig,
                              &g_pixel_createtex_orig_saved, (uintptr_t) hooked_createTexture, 1);
        }
        // Mechanism 7: ctr::ResourceManager::getData -- the file-level asset
        // read choke point (see its comment block above). Installed
        // unconditionally like the two hooks above; whether it substitutes
        // anything is decided by g_file_subst_enabled (set from `enable`
        // below) plus a non-empty registry, so leaving it patched in with
        // pixel graphics off costs one predictable branch per asset read.
        p_real_getData = (unsigned char *(*)(const void *, int *)) dlsym(h, PIXEL_SYM_GETDATA);
        if (!p_real_getData) {
            LOGE("pixel-gfx: symbol %s not found -- file substitution unavailable",
                 PIXEL_SYM_GETDATA);
        } else {
            g_pixel_getdata_slot = pixel_find_jump_slot(g_pixel_lib_base, PIXEL_SYM_GETDATA);
            pixel_patch_slot(g_pixel_getdata_slot, &g_pixel_getdata_orig,
                              &g_pixel_getdata_orig_saved, (uintptr_t) hooked_getData, 1);
        }
        LOGI("pixel-gfx: texture-replacement hooks installed: addImage-slot=%p createTexture-slot=%p",
             (void *) g_pixel_addimage_slot, (void *) g_pixel_createtex_slot);
        LOGI("pixel-gfx: file-substitution hook installed: getData-slot=%p (real=%p)",
             (void *) g_pixel_getdata_slot, (void *) p_real_getData);
    }

    uintptr_t addr = (uintptr_t) g_pixel_got_slot;
    long pagesize = sysconf(_SC_PAGESIZE);
    uintptr_t page = addr & ~(uintptr_t) (pagesize - 1);
    int orig_prot = pixel_page_prot_at(addr);
    int restore_prot = (orig_prot >= 0) ? orig_prot : PROT_READ;

    if (mprotect((void *) page, (size_t) pagesize, PROT_READ | PROT_WRITE) != 0) {
        LOGE("pixel-gfx: mprotect(RW) failed: %s", strerror(errno));
        return JNI_FALSE;
    }

    if (!g_pixel_orig_saved) {
        g_pixel_orig_value = *g_pixel_got_slot;
        g_pixel_orig_saved = 1;
    }
    *g_pixel_got_slot = enable ? (uintptr_t) g_pixel_alias_addr : g_pixel_orig_value;

    if (mprotect((void *) page, (size_t) pagesize, restore_prot) != 0) {
        LOGE("pixel-gfx: mprotect(restore 0x%x) failed: %s", restore_prot, strerror(errno));
        // Not fatal to the toggle itself (the write above already landed) --
        // just means this page is left more permissive than it started.
    }

    // Mechanism 6: probe (read back and log, never write) the filter state of
    // engine-generated textures after their upload -- the field/world paletted
    // index textures, palette LUTs and render-target allocations. Static RE
    // says these are already NEAREST; the value here is the log line that
    // proves it live. Only a flag; the glTexImage2D hook that reads it is
    // installed unconditionally above.
    g_pixel_probe_filters = enable ? 1 : 0;

    // Mechanism 7: file-level asset substitution (the field chip sheets).
    // Only a flag; the getData hook that reads it is installed
    // unconditionally above, so toggling the pref takes effect on the next
    // asset read without re-patching anything.
    g_file_subst_enabled = enable ? 1 : 0;

    pixel_patch_slot(g_pixel_texpi_slot, &g_pixel_texpi_orig, &g_pixel_texpi_orig_saved,
                      (uintptr_t) hooked_glTexParameteri, enable);
    pixel_patch_slot(g_pixel_texpf_slot, &g_pixel_texpf_orig, &g_pixel_texpf_orig_saved,
                      (uintptr_t) hooked_glTexParameterf, enable);
    // glTexImage2D is intentionally NOT re-patched here on every toggle --
    // it was installed unconditionally (enable=1) in the one-time setup
    // block above and must stay installed even when `enable` is false, so
    // texture replacement keeps working with pixel graphics off. See the
    // comment at its install site.
    pixel_patch_slot(g_pixel_genmip_slot, &g_pixel_genmip_orig, &g_pixel_genmip_orig_saved,
                      (uintptr_t) hooked_glGenerateMipmap, enable);

    LOGI("pixel-gfx: %s (aa-slot=%p value=%p; texpi-slot=%p texpf-slot=%p teximg-slot=%p "
         "genmip-slot=%p)",
         enable ? "enabled (GL_NEAREST)" : "disabled (GL_LINEAR)",
         (void *) g_pixel_got_slot, (void *) *g_pixel_got_slot,
         (void *) g_pixel_texpi_slot, (void *) g_pixel_texpf_slot,
         (void *) g_pixel_teximg_slot, (void *) g_pixel_genmip_slot);
    return JNI_TRUE;
}

// Enables/disables the 2x2 decimation done inside hooked_glTexImage2D (see
// the "mechanism 4" block above). Independent of nativeSetPixelGraphics's
// GOT patching -- this only flips a flag the hook already in place checks --
// so it's safe to call whether or not the glTexImage2D hook is installed
// (the flag is simply inert if it isn't). Off by default. Java flips it on
// right after nativeSetPixelGraphics() in applyPixelGraphicsPref.
JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetPixelDecimate(JNIEnv *env, jclass cls,
                                                                   jboolean on) {
    g_pixel_decimate = on ? 1 : 0;
    LOGI("pixel-gfx: decimate %s", g_pixel_decimate ? "enabled" : "disabled");
}

// Dumps the running pixel-graphics diagnostic counters (glTexImage2D calls,
// glGenerateMipmap calls, glTexParameteri LINEAR->NEAREST rewrites) as one
// LOGI line, on demand from Java.
JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeLogPixelStats(JNIEnv *env, jclass cls) {
    LOGI("pixel-gfx: stats texImage2D_calls=%u glGenerateMipmap_calls=%u texParam_rewrites=%u "
         "nearest_probed=%u nearest_was_linear=%u file_subst_registered=%d file_subst_hits=%u "
         "file_subst_misses=%u mod_subst_registered=%d mod_subst_hits=%u mod_subst_misses=%u",
         g_pixel_teximage_calls, g_pixel_genmipmap_calls, g_pixel_texparami_rewrites,
         g_pixel_nearest_probed, g_pixel_nearest_was_linear, g_file_subst_count,
         g_file_subst_hits, g_file_subst_misses, g_mod_subst_count, g_mod_subst_hits,
         g_mod_subst_misses);
}

// Registers the mechanism-7 file-substitution table (see the
// ctr::ResourceManager::getData comment block above): `names` are asset
// BASENAMES as the game asks for them (e.g. "mapchip_0_117_0.png") and
// `paths` the matching absolute paths of the replacement files on disk, one
// per name, same length. The two arrays are kept parallel rather than
// name + one shared directory so replacements can live in either of the two
// scanned orig_art directories (externalFilesDir and filesDir) at once.
//
// Replaces the table wholesale (resets g_file_subst_count first), so it is
// idempotent and safe to call again from the settings toggle. Nothing is read
// from disk here -- only names and paths are stored, and the file itself is
// read (into a fresh malloc()) inside hooked_getData on a hit -- so this is
// cheap enough to call early, before OrigArtCache's PNG-decoding refresh
// work, which matters: a field load that beats the registration would just
// see the shipped smoothed sheets.
//
// Returns the number of entries registered.
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeRegisterFileSubstitutions(
        JNIEnv *env, jclass cls, jobjectArray names, jobjectArray paths) {
    int count = 0;
    pthread_mutex_lock(&g_file_subst_mutex);
    g_file_subst_count = 0;
    if (names && paths) {
        jsize n = (*env)->GetArrayLength(env, names);
        jsize m = (*env)->GetArrayLength(env, paths);
        if (n != m) {
            LOGE("pixel-gfx: nativeRegisterFileSubstitutions: names/paths length mismatch "
                 "(%d/%d) -- registering nothing", (int) n, (int) m);
            n = 0;
        }
        for (jsize i = 0; i < n && g_file_subst_count < FILE_SUBST_MAX; i++) {
            jstring jname = (jstring) (*env)->GetObjectArrayElement(env, names, i);
            jstring jpath = (jstring) (*env)->GetObjectArrayElement(env, paths, i);
            const char *cname = jname ? (*env)->GetStringUTFChars(env, jname, NULL) : NULL;
            const char *cpath = jpath ? (*env)->GetStringUTFChars(env, jpath, NULL) : NULL;
            if (cname && cpath && cname[0] && cpath[0] &&
                strlen(cname) < FILE_SUBST_NAME_MAX && strlen(cpath) < FILE_SUBST_PATH_MAX) {
                file_subst_t *slot = &g_file_subst[g_file_subst_count++];
                memset(slot, 0, sizeof(*slot));
                strncpy(slot->name, cname, sizeof(slot->name) - 1);
                strncpy(slot->path, cpath, sizeof(slot->path) - 1);
            } else if (cname) {
                LOGE("pixel-gfx: file substitution: name/path empty or too long, skipping: %s",
                     cname);
            }
            if (cname) (*env)->ReleaseStringUTFChars(env, jname, cname);
            if (cpath) (*env)->ReleaseStringUTFChars(env, jpath, cpath);
            if (jname) (*env)->DeleteLocalRef(env, jname);
            if (jpath) (*env)->DeleteLocalRef(env, jpath);
        }
        count = g_file_subst_count;
    }
    pthread_mutex_unlock(&g_file_subst_mutex);
    LOGI("pixel-gfx: registered %d file substitution(s) (hook=%s, enabled=%d)",
         count, g_pixel_getdata_slot ? "installed" : "MISSING", g_file_subst_enabled);
    return count;
}

// Registers the mod-loader substitution table (see the mod_subst_t block
// above hooked_getData): `archivePaths` are FULL archive paths as the game
// asks for them (e.g. "Localize/en/msg/tech.txt"), `diskPaths` the matching
// absolute paths of the replacement files on disk, one per entry, same
// length. Unlike nativeRegisterFileSubstitutions above, these entries are
// never gated on the Pixel graphics pref, and match on the full path (after
// stripping a leading "./" or "/") rather than the basename, so a mod tree
// that mirrors the archive layout can't collide with a same-named file under
// a different directory.
//
// Replaces the mod table wholesale, independently of the orig_art table
// above -- ModManager calls this on every scan()/import/toggle, and it never
// disturbs g_file_subst[]. Builds the new hash table off to the side and
// only swaps it in under the mutex, so a lookup racing a rescan sees either
// the old table or the new one in full, never a partial rebuild; the old
// table is freed only after the swap (readers copy out from a matched slot
// while still holding the mutex -- see hooked_getData -- so nothing can be
// left holding a pointer into it once this returns).
//
// Returns the number of entries registered.
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeRegisterModSubstitutions(
        JNIEnv *env, jclass cls, jobjectArray archivePaths, jobjectArray diskPaths) {
    jsize n = 0;
    if (archivePaths && diskPaths) {
        n = (*env)->GetArrayLength(env, archivePaths);
        jsize m = (*env)->GetArrayLength(env, diskPaths);
        if (n != m) {
            LOGE("mods: nativeRegisterModSubstitutions: archivePaths/diskPaths length mismatch "
                 "(%d/%d) -- registering nothing", (int) n, (int) m);
            n = 0;
        }
    }

    int cap = next_pow2_at_least(n > 0 ? (int) n * 2 : 1);
    mod_subst_t *table = n > 0 ? (mod_subst_t *) calloc((size_t) cap, sizeof(mod_subst_t)) : NULL;
    if (n > 0 && !table) {
        LOGE("mods: nativeRegisterModSubstitutions: calloc(%d slots) failed -- registering nothing",
             cap);
        n = 0;
    }

    int count = 0;
    for (jsize i = 0; i < n; i++) {
        jstring jkey = (jstring) (*env)->GetObjectArrayElement(env, archivePaths, i);
        jstring jpath = (jstring) (*env)->GetObjectArrayElement(env, diskPaths, i);
        const char *ckey = jkey ? (*env)->GetStringUTFChars(env, jkey, NULL) : NULL;
        const char *cpath = jpath ? (*env)->GetStringUTFChars(env, jpath, NULL) : NULL;
        if (ckey && cpath && ckey[0] && cpath[0]) {
            const char *norm = normalize_archive_path(ckey);
            if (norm[0] && strlen(norm) < MOD_SUBST_KEY_MAX && strlen(cpath) < MOD_SUBST_PATH_MAX) {
                mod_subst_insert(table, cap, norm, cpath);
                count++;
            } else {
                LOGE("mods: substitution path empty or too long, skipping: %s", ckey);
            }
        }
        if (ckey) (*env)->ReleaseStringUTFChars(env, jkey, ckey);
        if (cpath) (*env)->ReleaseStringUTFChars(env, jpath, cpath);
        if (jkey) (*env)->DeleteLocalRef(env, jkey);
        if (jpath) (*env)->DeleteLocalRef(env, jpath);
    }

    pthread_mutex_lock(&g_mod_subst_mutex);
    mod_subst_t *old = g_mod_subst;
    g_mod_subst = table;
    g_mod_subst_cap = table ? cap : 0;
    g_mod_subst_count = table ? count : 0;
    g_mod_subst_hits = 0;
    g_mod_subst_misses = 0;
    pthread_mutex_unlock(&g_mod_subst_mutex);
    free(old);

    LOGI("mods: registered %d substitution(s) (table capacity=%d, hook=%s)",
         count, cap, g_pixel_getdata_slot ? "installed" : "MISSING");
    return count;
}

// Loads the whole replacement registry from a text index built by Java's
// OrigArtCache#refresh: `indexPath` is "<filesDir>/orig_art_cache/index.txt",
// one line per sheet, "<name> <w> <h> <alphaFp hex16> <redFp hex16>" (name is
// the asset basename, e.g. "c000_0.png", matched against g_pending_tex_path
// -- see mechanism 5 above -- or, failing that, by content fingerprint
// against alphaFp/redFp -- see mechanism 5b / tex_fingerprint above; fps are
// zero-padded lowercase 16-hex-digit, e.g. via Java's "%016x" on a long).
// `rgbaDir` is the directory holding "<name>.rgbz" (RGBZ-header + zlib
// stream of tightly packed PREMULTIPLIED RGBA8888, w*h*4 bytes each once
// inflated) -- each entry's rgba_path is built as "<rgbaDir>/<name>.rgbz"
// and read lazily (fread) and inflated on a match inside
// hooked_glTexImage2D, never held decoded here. Replaces the registry
// wholesale (resets g_tex_repl_count first), so this is idempotent and safe
// to call again from the settings toggle. A malformed line (wrong field
// count, empty/too-long name, non-positive or implausible w*h*4) is skipped
// and logged rather than aborting the whole load. Called from a background
// Java thread at boot and from the pixel-graphics settings toggle; consulted
// from the GL thread inside hooked_glTexImage2D -- g_tex_repl_mutex covers
// the handoff. Returns the number of entries loaded (0 if indexPath/rgbaDir
// is null or the index can't be opened).
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeLoadTextureReplacementIndex(
        JNIEnv *env, jclass cls, jstring indexPath, jstring rgbaDir) {
    if (!indexPath || !rgbaDir) return 0;
    const char *cindex = (*env)->GetStringUTFChars(env, indexPath, NULL);
    const char *cdir = cindex ? (*env)->GetStringUTFChars(env, rgbaDir, NULL) : NULL;
    int count = 0;

    if (cindex && cdir) {
        FILE *f = fopen(cindex, "r");
        if (f) {
            pthread_mutex_lock(&g_tex_repl_mutex);
            g_tex_repl_count = 0;
            char line[512];
            while (fgets(line, sizeof(line), f) && g_tex_repl_count < TEX_REPL_MAX) {
                char name[64];
                int w = 0, h = 0;
                unsigned long long afp = 0, rfp = 0;
                int n = sscanf(line, "%63s %d %d %16llx %16llx", name, &w, &h, &afp, &rfp);
                if (n != 5) continue;
                if (w <= 0 || h <= 0) continue;
                size_t nlen = strlen(name);
                if (nlen == 0 || nlen >= TEX_REPL_NAME_MAX) {
                    LOGE("pixel-gfx: index: name empty/too long, skipping: %s", name);
                    continue;
                }
                size_t needed = (size_t) w * (size_t) h * 4;
                if (needed == 0 || needed > (size_t) 64 * 1024 * 1024) {
                    LOGE("pixel-gfx: index: implausible size %dx%d for %s, skipping", w, h, name);
                    continue;
                }
                tex_replacement_t *slot = &g_tex_repl[g_tex_repl_count++];
                memset(slot, 0, sizeof(*slot));
                strncpy(slot->name, name, sizeof(slot->name) - 1);
                slot->w = w;
                slot->h = h;
                slot->alpha_fp = (uint64_t) afp;
                slot->red_fp = (uint64_t) rfp;
                snprintf(slot->rgba_path, sizeof(slot->rgba_path), "%s/%s.rgbz", cdir, name);
            }
            count = g_tex_repl_count;
            pthread_mutex_unlock(&g_tex_repl_mutex);
            fclose(f);
        } else {
            LOGE("pixel-gfx: nativeLoadTextureReplacementIndex: failed to open %s", cindex);
        }
    }

    if (cdir) (*env)->ReleaseStringUTFChars(env, rgbaDir, cdir);
    if (cindex) (*env)->ReleaseStringUTFChars(env, indexPath, cindex);
    LOGI("pixel-gfx: loaded %d texture replacement(s) from index", count);
    return count;
}

// Clears the replacement registry (used when the pixel-graphics pref is
// toggled off). No pixel buffers to free -- entries are just name/size/
// fingerprint/path -- so this is just a count reset under the mutex.
JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeClearTextureReplacements(JNIEnv *env, jclass cls) {
    pthread_mutex_lock(&g_tex_repl_mutex);
    g_tex_repl_count = 0;
    pthread_mutex_unlock(&g_tex_repl_mutex);
    LOGI("pixel-gfx: cleared all texture replacements");
}

// Read from the translated-65816 layer's virtual SNES memory ("Asm" buffer).
JNIEXPORT jbyteArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeReadAsmMem(JNIEnv *env, jclass cls,
                                                           jint off, jint len) {
    if (len <= 0 || len > 0x10000 || off < 0 || off > 0x400000 || !g_asm_mem_slot) return NULL;
    uint8_t *mem = *g_asm_mem_slot;
    if (!plausible_ptr(mem)) {
        LOGI("asm mem implausible: %p", (void *)mem);
        return NULL;
    }
    jbyteArray arr = (*env)->NewByteArray(env, len);
    if (!arr) return NULL;
    (*env)->SetByteArrayRegion(env, arr, 0, len, (const jbyte *)(mem + off));
    return arr;
}

// Copy of character data block idx (0x154 bytes), or null.
JNIEXPORT jbyteArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeReadChara(JNIEnv *env, jclass cls, jint idx) {
    if (idx < 0 || idx > 7) return NULL;
    uint8_t *sfc = sfc_work();
    if (!sfc) return NULL;
    uint8_t *block = sfc + CHARA_BASE + (size_t)idx * CHARA_STRIDE;
    jbyteArray arr = (*env)->NewByteArray(env, CHARA_STRIDE);
    if (!arr) return NULL;
    (*env)->SetByteArrayRegion(env, arr, 0, CHARA_STRIDE, (const jbyte *)block);
    return arr;
}

// Probe: treat *(sfcWork + slotOff) as a pointer to the virtual SNES memory
// and copy len bytes from memOff within it. Returns null if implausible.
JNIEXPORT jbyteArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeProbeWork(JNIEnv *env, jclass cls,
                                                          jint slotOff, jint memOff, jint len) {
    if (len <= 0 || len > 0x10000 || memOff < 0 || memOff > 0x400000) return NULL;
    uint8_t *sfc = sfc_work();
    if (!sfc) return NULL;
    uint8_t *mem = *(uint8_t **)(sfc + slotOff);
    if (!plausible_ptr(mem)) {
        LOGI("probe slot +0x%x: implausible ptr %p (sfc=%p)", slotOff, (void *)mem, (void *)sfc);
        return NULL;
    }
    jbyteArray arr = (*env)->NewByteArray(env, len);
    if (!arr) return NULL;
    (*env)->SetByteArrayRegion(env, arr, 0, len, (const jbyte *)(mem + memOff));
    return arr;
}

static void scan_region(const char *name, uint8_t *base, int len) {
    if (!plausible_ptr(base)) { LOGI("scan %s: bad base %p", name, (void *)base); return; }
    // nonzero 4KB page map
    char map[200];
    int pages = len / 0x1000;
    if (pages > 190) pages = 190;
    for (int p = 0; p < pages; p++) {
        int nz = 0;
        for (int i = 0; i < 0x1000; i++) {
            if (base[p * 0x1000 + i]) { nz = 1; break; }
        }
        map[p] = nz ? '1' : '.';
    }
    map[pages] = 0;
    LOGI("scan %s pages(4K): %s", name, map);

    static const uint8_t ascii[] = {'C', 'r', 'o', 'n', 'o'};
    static const uint8_t snes[]  = {0xA2, 0xD1, 0xCE, 0xCD, 0xCE};
    int hits = 0;
    for (int i = 0; i + 5 < len && hits < 8; i++) {
        if (!memcmp(base + i, ascii, 5)) { LOGI("scan %s: ASCII 'Crono' @0x%x", name, i); hits++; }
        else if (!memcmp(base + i, snes, 5)) { LOGI("scan %s: SNES 'Crono' @0x%x", name, i); hits++; }
    }
    hits = 0;
    for (int i = 0; i + 4 < len && hits < 20; i++) {
        if (base[i] == 0x46 && base[i + 1] == 0 && base[i + 2] == 0x46 && base[i + 3] == 0) {
            LOGI("scan %s: hp70/70 u16 pair @0x%x", name, i);
            hits++;
        }
    }
    // u32 value 70 (0x46 00 00 00), aligned — the port uses int fields widely
    hits = 0;
    for (int i = 0; i + 8 <= len && hits < 24; i += 4) {
        if (*(uint32_t *)(base + i) == 70) {
            LOGI("scan %s: u32 70 @0x%x", name, i);
            hits++;
        }
    }
}

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeScan(JNIEnv *env, jclass cls) {
    uint8_t *sfc = sfc_work();
    if (sfc) scan_region("cSfcWork", sfc, 0x10000);
    if (g_asm_mem_slot && plausible_ptr(*g_asm_mem_slot)) {
        scan_region("asmMem", *g_asm_mem_slot, 0x30000);
    }
}

// ---------------------------------------------------------------------------
// Location name: ChronoCanvas::getFieldMapName() returns std::string by value
// (sret). Must run on the GL thread; result cached for the UI poller.
// ---------------------------------------------------------------------------

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeUpdateMapName(JNIEnv *env, jclass cls) {
    if (!p_getFieldMapName || !p_getInstance) return;
    void *canvas = p_getInstance();
    if (!canvas) return;
    CppStr s = p_getFieldMapName(canvas);
    uint8_t *b = s.raw;
    if ((b[0] & 1) == 0) {
        int len = b[0] >> 1;
        if (len > 22) len = 22;
        memcpy(g_map_name, b + 1, len);
        g_map_name[len] = 0;
    } else {
        uint64_t len; char *data;
        memcpy(&len, b + 8, 8);
        memcpy(&data, b + 16, 8);
        if (len < sizeof(g_map_name) && data) {
            memcpy(g_map_name, data, len);
            g_map_name[len] = 0;
        }
        // long-mode heap buffer intentionally not freed (never hit for CT names)
    }
}

JNIEXPORT jstring JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetMapName(JNIEnv *env, jclass cls) {
    return (*env)->NewStringUTF(env, g_map_name);
}

// Current field-map/location id, straight off ChronoCanvas -- a plain int32
// read (no scene-graph walk), so unlike nativeUpdateMapName this is safe to
// call from any thread. -1 when the canvas or the read is unavailable.
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetFieldMapId(JNIEnv *env, jclass cls) {
    if (!p_getInstance) return -1;
    uint8_t *canvas = (uint8_t *)p_getInstance();
    if (!canvas) return -1;
    int32_t id;
    if (!safe_read(canvas + FIELD_MAP_ID_OFFSET, &id, sizeof(id))) return -1;
    return (jint) id;
}

// Party leader's in-field tile position, from the CHARACTER_DATa record for
// party slot 1 (record index 1, i.e. cSfcWork + CHARA_BASE + 1*CHARA_STRIDE
// -- same base/stride as nativeReadChara). Verified live by differential
// dumps: int32 X tile @+0x80, int32 X*256 sub-tile @+0x84, int32 Y tile
// @+0x8c, int32 Y*256 sub-tile @+0x90 (Y grows downward). Only meaningful in
// field maps, not on the overworld. Plain safe_read, so like
// nativeGetFieldMapId this is safe to call from any thread. Returns [x, y]
// as floats (sub-tile / 256.0f, preferred for sub-pixel precision; falls
// back to the plain tile ints if the sub-tile read fails), or NULL if the
// record is unreadable.
#define FIELD_POS_X_TILE_OFFSET  0x80
#define FIELD_POS_X_SUB_OFFSET   0x84
#define FIELD_POS_Y_TILE_OFFSET  0x8c
#define FIELD_POS_Y_SUB_OFFSET   0x90

JNIEXPORT jfloatArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetFieldPos(JNIEnv *env, jclass cls) {
    uint8_t *sfc = sfc_work();
    if (!sfc) return NULL;
    uint8_t *rec = sfc + CHARA_BASE + 1 * CHARA_STRIDE;

    int32_t xSub, ySub;
    int gotXSub = safe_read(rec + FIELD_POS_X_SUB_OFFSET, &xSub, sizeof(xSub));
    int gotYSub = safe_read(rec + FIELD_POS_Y_SUB_OFFSET, &ySub, sizeof(ySub));

    float x, y;
    if (gotXSub && gotYSub) {
        x = xSub / 256.0f;
        y = ySub / 256.0f;
    } else {
        int32_t xTile, yTile;
        if (!safe_read(rec + FIELD_POS_X_TILE_OFFSET, &xTile, sizeof(xTile))) return NULL;
        if (!safe_read(rec + FIELD_POS_Y_TILE_OFFSET, &yTile, sizeof(yTile))) return NULL;
        x = (float) xTile;
        y = (float) yTile;
    }

    jfloatArray arr = (*env)->NewFloatArray(env, 2);
    if (!arr) return NULL;
    float buf[2] = { x, y };
    (*env)->SetFloatArrayRegion(env, arr, 0, 2, buf);
    return arr;
}

// Current overworld/era id, decoded from the u16 raw world selector at Asm
// mem 0x2E100 (2 bytes before the party position halfwords at 0x2E102/
// 0x2E103 -- see world_era_report.md, cross-checked against
// WorldImpl::InitWorldMap's own decode: id = raw - 0x1F0, valid for raw in
// [0x1F0, 0x1FA] i.e. id 0..10; era 0 = 1000 AD, 1 = 600 AD, 2 = 2300 AD,
// 3 = 65,000,000 BC, 4 = 12,000 BC, others are special maps). Returns -1 if
// the Asm buffer isn't attached/plausible, the read fails, or raw is out of
// that range (WorldImpl itself keeps the previous decoded value when raw is
// out of range; -1 here just means "don't trust this snapshot", callers
// already treat -1 as unknown). Plain safe_read off the same global Asm
// buffer nativeReadAsmMem uses, so safe to call from any thread.
#define WORLD_ERA_RAW_OFFSET 0x2E100
#define WORLD_ERA_RAW_MIN    0x1F0
#define WORLD_ERA_RAW_MAX    0x1FA

static int g_last_logged_world_era = -2; // -2 = never logged; distinct from the -1 "unknown" return value

JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldEra(JNIEnv *env, jclass cls) {
    int era = -1;
    if (g_asm_mem_slot) {
        uint8_t *mem = *g_asm_mem_slot;
        if (plausible_ptr(mem)) {
            uint16_t raw;
            if (safe_read(mem + WORLD_ERA_RAW_OFFSET, &raw, sizeof(raw))
                    && raw >= WORLD_ERA_RAW_MIN && raw <= WORLD_ERA_RAW_MAX) {
                era = raw - WORLD_ERA_RAW_MIN;
            }
        }
    }
    if (era != g_last_logged_world_era) {
        LOGI("world era: %d (was %d)", era, g_last_logged_world_era);
        g_last_logged_world_era = era;
    }
    return (jint) era;
}

// In-game overworld MAP overview mode byte, at Asm mem 0x2E27C --
// WorldScene::mapButton() writes 6 there when the player opens the map
// screen (see world_era_report.md); no confirmed value for "closed" was
// found in the disassembly pass (no writer other than mapButton's own str
// was located), so this is exposed as a raw byte (0..255) rather than a
// decoded bool -- callers should treat "== 6" as "map screen open" and log/
// observe live what it reads the rest of the time. Returns -1 if the Asm
// buffer isn't attached/plausible or the read fails. Plain safe_read, safe
// to call from any thread.
#define WORLD_MAP_MODE_OFFSET 0x2E27C

static int g_last_logged_world_map_mode = -2; // -2 = never logged; distinct from the -1 "unknown" return value

JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldMapMode(JNIEnv *env, jclass cls) {
    int mode = -1;
    if (g_asm_mem_slot) {
        uint8_t *mem = *g_asm_mem_slot;
        if (plausible_ptr(mem)) {
            uint8_t raw;
            if (safe_read(mem + WORLD_MAP_MODE_OFFSET, &raw, sizeof(raw))) {
                mode = raw;
            }
        }
    }
    if (mode != g_last_logged_world_map_mode) {
        LOGI("world map mode: %d (was %d)", mode, g_last_logged_world_map_mode);
        g_last_logged_world_map_mode = mode;
    }
    return (jint) mode;
}

// ---------------------------------------------------------------------------
// Battle flag: is the running scene (or a shallow child) a battle scene?
// Must run on the GL thread (scene graph unsafe off-thread) -- cached like
// the map name above.
// ---------------------------------------------------------------------------

static int g_in_battle;
static void *g_battle_node;   // cached SceneBattle instance ptr (GL thread writes, any thread reads)
static int g_battle_was;      // previous g_in_battle value, for edge-triggered "started/ended" logging
static int g_last_logged_selected = -1; // toggle index last logged as selected, for on-change-only logging

// ---------------------------------------------------------------------------
// Scene-graph access (must run on the GL thread via Cocos2dxHelper.runOnGLThread)
// ---------------------------------------------------------------------------

static int plausible_any(const void *p) {
    uintptr_t v = (uintptr_t)p & 0x00ffffffffffffffull;
    return v > 0x1000000ull && v < (1ull << 48);
}

// Fault-proof read: validates the address instead of crashing on garbage.
static int safe_read(const void *addr, void *out, size_t len) {
    if (!plausible_any(addr)) return 0;
    struct iovec local = { out, len };
    struct iovec remote = { (void *)addr, len };
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)len;
}

// Itanium ABI: vtable[-1] = type_info*, whose name char* sits at +8.
// Copies the class name into buf; NULL if any link in the chain is bogus.
static const char *type_name(void *obj, char *buf, int cap) {
    void **vt; void *ti; char *nm;
    if (!plausible_ptr(obj)) return NULL;
    if (!safe_read(obj, &vt, 8) || !plausible_ptr(vt)) return NULL;
    if (!safe_read(vt - 1, &ti, 8) || !plausible_ptr(ti)) return NULL;
    if (!safe_read((char *)ti + 8, &nm, 8) || !plausible_any(nm)) return NULL;
    if (!safe_read(nm, buf, (size_t)cap - 1)) return NULL;
    buf[cap - 1] = 0;
    for (char *c = buf; *c; c++) {
        if (*c < 0x21 || *c > 0x7e) { *c = 0; break; }
    }
    return buf[0] ? buf : NULL;
}

// libc++ std::string (SSO): even first byte = short (len = b0>>1, data at +1);
// odd = long (data ptr at +16, size at +8).
static const char *sso_cstr(void *str, char *buf, int cap) {
    uint8_t s[24];
    buf[0] = 0;
    if (!safe_read(str, s, 24)) return buf;
    if ((s[0] & 1) == 0) {
        int len = s[0] >> 1;
        if (len >= cap) len = cap - 1;
        if (len > 22) len = 22;
        memcpy(buf, s + 1, len);
        buf[len] = 0;
    } else {
        uint64_t len; char *data;
        memcpy(&len, s + 8, 8);
        memcpy(&data, s + 16, 8);
        if (len < (uint64_t)cap && safe_read(data, buf, len)) buf[len] = 0;
        else buf[0] = 0;
    }
    return buf;
}

static void *find_running_scene(void) {
    char tb[96];
    if (!p_dir_getInstance) return NULL;
    uint8_t *dir = (uint8_t *)p_dir_getInstance();
    if (!plausible_ptr(dir)) return NULL;
    for (int off = 0; off < 0x300; off += 8) {
        void *p;
        if (!safe_read(dir + off, &p, 8)) continue;
        const char *tn = type_name(p, tb, sizeof(tb));
        if (tn && strstr(tn, "Scene")) {
            return p;
        }
    }
    return NULL;
}

// Depth-<=2 check: the scene itself (depth 0) or a direct child (depth 1)
// with an RTTI type name containing "Battle". Cheap and shallow on purpose --
// no full tree walk needed just to answer "are we in a battle".
static int node_or_children_is_battle(void *node, int depth, int max_depth) {
    char tb[96];
    const char *tn = type_name(node, tb, sizeof(tb));
    if (tn && strstr(tn, "Battle")) return 1;
    if (depth >= max_depth || !p_node_getChildren) return 0;
    void *vecp = p_node_getChildren(node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return 0;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return 0;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (safe_read(c, &child, 8) &&
                node_or_children_is_battle(child, depth + 1, max_depth)) return 1;
    }
    return 0;
}

// Recursive scene-graph search for a node whose RTTI type name contains
// `pat` (e.g. "SceneBattle"). Same child-walking shape as hide_walk/
// node_or_children_is_battle above. GL thread only -- the scene graph is
// unsafe to touch off-thread.
static void *find_node_by_type_rec(void *node, const char *pat, int depth, int max_depth) {
    char tb[96];
    const char *tn = type_name(node, tb, sizeof(tb));
    if (tn && strstr(tn, pat)) return node;
    if (depth >= max_depth || !p_node_getChildren) return NULL;
    void *vecp = p_node_getChildren(node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return NULL;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return NULL;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (safe_read(c, &child, 8)) {
            void *found = find_node_by_type_rec(child, pat, depth + 1, max_depth);
            if (found) return found;
        }
    }
    return NULL;
}

static void *find_node_by_type(void *root, const char *pat, int max_depth) {
    return find_node_by_type_rec(root, pat, 0, max_depth);
}

// ---------------------------------------------------------------------------
// Battle command toggles: the Battle node's cocos2d::Menu contains ~17
// MenuItemToggle children (Attack/Tech/Item/etc.), a handful visible at any
// time. For each, cache its on-screen center (worldspace, via
// convertToWorldSpace on {contentSize/2}) and effective visibility (its own
// isVisible AND every ancestor's, down to the Battle node) so a later phase
// can mirror the buttons on the second screen and forward taps. GL thread
// only -- called from nativeUpdateBattleFlag, which already runs there.
// ---------------------------------------------------------------------------

// MenuItemToggle member offsets (arm64, from setter disasm): _selected (bool,
// u8) at +0x2F8, _selectedIndex (u32) at +0x330.
#define TOGGLE_SELECTED_OFFSET       0x2F8
#define TOGGLE_SELECTED_INDEX_OFFSET 0x330

// Auto Battle toggle pointer chase (arm64, from disasm): Battle node
// (g_battle_node) +0x320 -> SceneBattle*; SceneBattle +0x2180 -> BattleMenu*;
// BattleMenu +0x1e8 -> the Auto Battle cocos2d::MenuItemToggle* (created by
// BattleMenu::autoButton). BattleMenu::isAutoBattle() is literally
// `toggle->_selectedIndex != 0` at TOGGLE_SELECTED_INDEX_OFFSET above.
#define SCENEBATTLE_OFFSET      0x320
#define SCENEBATTLE_BATTLEMENU_OFFSET 0x2180
#define BATTLEMENU_AUTOTOGGLE_OFFSET  0x1e8

#define MAX_BATTLE_TOGGLES 24
typedef struct { float x, y; int visible; int selected; uint32_t selectedIndex; void *node; } BattleToggle;
static BattleToggle g_battle_toggles[MAX_BATTLE_TOGGLES];
static int g_battle_toggle_count;

// Index into g_battle_toggles of the Auto Battle MenuItemToggle (BattleMenu
// +0x1e8, resolved fresh each scan in nativeUpdateBattleFlag below by
// pointer match against the toggle nodes collect_toggles_rec just walked),
// or -1 when not found / not in battle. Cached for
// nativeGetBattleAutoToggleIndex (any-thread plain read).
static int g_battle_auto_toggle_index = -1;
// Rate-limit the "auto toggle index" log line to once per change (index,
// visibility, or selectedIndex), like g_last_logged_selected above -- all
// three, not just the index, so a visibility flicker independent of the
// index (e.g. tied to the command menu opening/closing) shows up too.
static int g_last_logged_auto_toggle_index = -2;
static int g_last_logged_auto_toggle_vis = -2;
static uint32_t g_last_logged_auto_toggle_selidx = 0xffffffffu;

static void collect_toggles_rec(void *node, int depth, int max_depth, int ancestors_visible) {
    if (g_battle_toggle_count >= MAX_BATTLE_TOGGLES) return;
    char tb[96];
    const char *tn = type_name(node, tb, sizeof(tb));
    if (!tn) return;
    uint8_t visb = 0;
    int vis = safe_read((uint8_t *)node + NODE_VISIBLE, &visb, 1) && visb;
    int this_visible = ancestors_visible && vis;
    if (strstr(tn, "MenuItemToggle")) {
        float wx, wy;
        // Design zoom active: exact 1920x1080 screen px (see
        // designzoom_screen_px / nativeGetBattleToggleSpace); otherwise the
        // legacy summed-position walk PartySnapshot's affine is calibrated to.
        if (designzoom_screen_px(node, &wx, &wy) || node_world_center(node, &wx, &wy)) {
            uint8_t selb = 0;
            uint32_t selIdx = 0;
            safe_read((uint8_t *)node + TOGGLE_SELECTED_OFFSET, &selb, 1);
            safe_read((uint8_t *)node + TOGGLE_SELECTED_INDEX_OFFSET, &selIdx, 4);
            g_battle_toggles[g_battle_toggle_count].x = wx;
            g_battle_toggles[g_battle_toggle_count].y = wy;
            g_battle_toggles[g_battle_toggle_count].visible = this_visible ? 1 : 0;
            g_battle_toggles[g_battle_toggle_count].selected = selb ? 1 : 0;
            g_battle_toggles[g_battle_toggle_count].selectedIndex = selIdx;
            g_battle_toggles[g_battle_toggle_count].node = node;
            g_battle_toggle_count++;
        }
        return; // toggles have no meaningful children to recurse into
    }
    if (depth >= max_depth || !p_node_getChildren) return;
    void *vecp = p_node_getChildren(node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (safe_read(c, &child, 8) && g_battle_toggle_count < MAX_BATTLE_TOGGLES)
            collect_toggles_rec(child, depth + 1, max_depth, this_visible);
    }
}

// Live battle HP/state lives behind a pointer at SceneBattle+0x8 (getwork8/
// getwork16 both do `x8 = *(this+0x8); return *(this_type*)(x8+idx)`), and
// SceneBattle::getNChara16 reads a second pointer at +0x68. CT battles are
// field-layer -- no dedicated battle Scene is pushed -- so the way to find
// the SceneBattle instance is a shallow scene-graph search for a node whose
// RTTI type name contains "SceneBattle" somewhere under the running scene.
// (An earlier heuristic read a flag byte at cSfcWork+0x7651; that proved
// wrong -- it read 0 during a real battle -- and is replaced by this.)
// Battle list submenu (Tech/Item) cache -- declared here (statics must
// precede use) so nativeUpdateBattleFlag below can reset it on battle-end;
// filled by collect_battle_list, defined further down with the rest of the
// scan (after g_battle_toggles/nativeGetBattleToggles) but called from here
// so it runs in the same GL-thread scan/cadence that fills g_battle_toggles.
#define MAX_BATTLE_LIST_ROWS 64
typedef struct { int32_t id; int usable; int32_t extra; float x, y; } BattleListRow;
static int g_battle_list_kind = -1; // -1 none, 0 Tech, 1 Item
static int g_battle_list_count;
static BattleListRow g_battle_list_rows[MAX_BATTLE_LIST_ROWS];
// Rate-limit the summary log line to once per kind/count change.
static int g_last_logged_list_kind = -2;
static int g_last_logged_list_count = -1;
static void collect_battle_list(void *battle_node);

// Resolves the Auto Battle MenuItemToggle via the safe_read chain documented
// at BATTLEMENU_AUTOTOGGLE_OFFSET above, then finds which entry
// collect_toggles_rec just collected into g_battle_toggles has a matching
// `node` pointer -- identifying the auto toggle by POINTER, not by its
// (unstable) position in the vector. Returns the index, or -1 if any link in
// the chain is unreadable/implausible or no collected toggle matches.
// GL thread only -- called from nativeUpdateBattleFlag right after
// collect_toggles_rec, which fills g_battle_toggles/g_battle_toggle_count.
static int resolve_battle_auto_toggle_index(void *battle_node) {
    if (!battle_node) return -1;
    uint8_t *sb = NULL;
    if (!safe_read((uint8_t *)battle_node + SCENEBATTLE_OFFSET, &sb, sizeof(sb))
            || !plausible_any(sb)) {
        return -1;
    }
    uint8_t *bm = NULL;
    if (!safe_read(sb + SCENEBATTLE_BATTLEMENU_OFFSET, &bm, sizeof(bm))
            || !plausible_any(bm)) {
        return -1;
    }
    void *autoToggle = NULL;
    if (!safe_read(bm + BATTLEMENU_AUTOTOGGLE_OFFSET, &autoToggle, sizeof(autoToggle))
            || !plausible_any(autoToggle)) {
        return -1;
    }
    for (int i = 0; i < g_battle_toggle_count; i++) {
        if (g_battle_toggles[i].node == autoToggle) return i;
    }
    return -1;
}

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeApplyGameSpeed(JNIEnv *env, jclass cls);

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeUpdateBattleFlag(JNIEnv *env, jclass cls) {
    // Re-assert the fast-forward speed here too (this already runs on the GL
    // thread 2x/s) in case anything ever resets Scheduler::_timeScale.
    Java_com_kalenjohnson_chronoduo_GameState_nativeApplyGameSpeed(env, cls);
    void *scene = find_running_scene();
    void *node = scene ? find_node_by_type(scene, "Battle", 2) : NULL;
    g_battle_node = node;
    g_in_battle = (node != NULL);
    g_battle_toggle_count = 0;
    if (node) {
        char tb[96];
        const char *tn = type_name(node, tb, sizeof(tb));
        LOGI("battle node: %p type=%s", node, tn ? tn : "?");
        collect_toggles_rec(node, 0, 3, 1);
        collect_battle_list(node);
        for (int i = 0; i < g_battle_toggle_count; i++) {
            if (g_battle_toggles[i].visible) {
                LOGI("battle toggle[%d]: x=%.1f y=%.1f vis=1", i,
                     g_battle_toggles[i].x, g_battle_toggles[i].y);
            }
        }
        // Selection mirroring verification: log (battle only, on change
        // only) which toggle index reports _selected, so a dpad move on the
        // controller's cursor can be confirmed to reach the panel's
        // highlight within one poll tick.
        int sel_idx = -1;
        for (int i = 0; i < g_battle_toggle_count; i++) {
            if (g_battle_toggles[i].selected) { sel_idx = i; break; }
        }
        if (sel_idx != g_last_logged_selected) {
            LOGI("battle selection: toggle[%d] selected (was %d)", sel_idx, g_last_logged_selected);
            g_last_logged_selected = sel_idx;
        }
        g_battle_auto_toggle_index = resolve_battle_auto_toggle_index(node);
        int auto_vis = g_battle_auto_toggle_index >= 0
                ? g_battle_toggles[g_battle_auto_toggle_index].visible : -1;
        uint32_t auto_selidx = g_battle_auto_toggle_index >= 0
                ? g_battle_toggles[g_battle_auto_toggle_index].selectedIndex : 0;
        if (g_battle_auto_toggle_index != g_last_logged_auto_toggle_index
                || auto_vis != g_last_logged_auto_toggle_vis
                || auto_selidx != g_last_logged_auto_toggle_selidx) {
            LOGI("battle auto toggle: index=%d vis=%d selIdx=%u (was index=%d vis=%d)",
                 g_battle_auto_toggle_index, auto_vis, auto_selidx,
                 g_last_logged_auto_toggle_index, g_last_logged_auto_toggle_vis);
            g_last_logged_auto_toggle_index = g_battle_auto_toggle_index;
            g_last_logged_auto_toggle_vis = auto_vis;
            g_last_logged_auto_toggle_selidx = auto_selidx;
        }
    } else {
        g_last_logged_selected = -1; // battle ended/not found -- reset so re-entry logs fresh
        g_battle_list_kind = -1;
        g_battle_list_count = 0;
        g_last_logged_list_kind = -2;
        g_last_logged_list_count = -1;
        g_battle_auto_toggle_index = -1;
        g_last_logged_auto_toggle_index = -2;
        g_last_logged_auto_toggle_vis = -2;
        g_last_logged_auto_toggle_selidx = 0xffffffffu;
    }
    if (g_in_battle != g_battle_was) {
        LOGI("battle %s", g_in_battle ? "started" : "ended");
        g_battle_was = g_in_battle;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetBattleFlag(JNIEnv *env, jclass cls) {
    return g_in_battle ? JNI_TRUE : JNI_FALSE;
}

// Cached battle command toggles, as flat [x0,y0,vis0,sel0,selIdx0, ...]
// quintuples (vis/sel are 0.0/1.0; selIdx is the toggle's raw _selectedIndex,
// cast to float -- exact for the small ints this field ever holds). Empty
// array when not in battle. Populated on the GL thread by
// nativeUpdateBattleFlag; safe to call from any thread (plain read of the
// cached array, single-writer/racy-reader like the rest of this file).
JNIEXPORT jfloatArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetBattleToggles(JNIEnv *env, jclass cls) {
    int count = g_battle_toggle_count;
    jfloatArray arr = (*env)->NewFloatArray(env, count * 5);
    if (!arr) return NULL;
    if (count > 0) {
        float buf[MAX_BATTLE_TOGGLES * 5];
        for (int i = 0; i < count; i++) {
            buf[i * 5 + 0] = g_battle_toggles[i].x;
            buf[i * 5 + 1] = g_battle_toggles[i].y;
            buf[i * 5 + 2] = g_battle_toggles[i].visible ? 1.0f : 0.0f;
            buf[i * 5 + 3] = g_battle_toggles[i].selected ? 1.0f : 0.0f;
            buf[i * 5 + 4] = (float) g_battle_toggles[i].selectedIndex;
        }
        (*env)->SetFloatArrayRegion(env, arr, 0, count * 5, buf);
    }
    return arr;
}

// Index into the nativeGetBattleToggles array of the Auto Battle toggle (see
// resolve_battle_auto_toggle_index/g_battle_auto_toggle_index above), or -1
// when not found / not in battle. Populated on the GL thread by
// nativeUpdateBattleFlag; safe to call from any thread (plain read of the
// cached int, like nativeGetBattleToggles above).
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetBattleAutoToggleIndex(JNIEnv *env, jclass cls) {
    return g_battle_auto_toggle_index;
}

// ---------------------------------------------------------------------------
// Battle list submenus (Tech/Item): mirror whichever BattleTechMenu/
// BattleItemMenu is currently open (BattleListMenuBase offsets from NOTES.md
// "Battle UI hiding, battle MP, list submenus" RE record). Collected in the
// same GL-thread scan that fills g_battle_toggles above (called from
// nativeUpdateBattleFlag, right after collect_toggles_rec), so it shares its
// thread/cadence. GL thread only -- touches the live scene graph.
// ---------------------------------------------------------------------------

// BattleListMenuBase (this-relative) member offsets, arm64.
#define BATTLELIST_SCROLLVIEW  0x330
#define BATTLELIST_ISOPEN      0x380
#define BATTLELIST_VEC_BEGIN   0x388
#define BATTLELIST_VEC_END     0x390
#define BATTLELIST_ROW_STRIDE  12

// MAX_BATTLE_LIST_ROWS, BattleListRow, g_battle_list_kind/count/rows and
// g_last_logged_list_kind/count are declared earlier, right before
// nativeUpdateBattleFlag (statics must precede use there too).

// Reads the on-screen row-button node for row `i` and its world center.
// Preferred path: BattleListMenuBase::getElement(int) const, a bounds-
// checked accessor the game itself uses (getButton/scrollToChildIfNeeded)
// to reach the row buttons -- this is required because cocos2d::ui::
// ScrollView overrides the virtual getChildren() to return its *inner
// container's* children, so the dlsym'd non-virtual Node::getChildren on
// the ScrollView object sees an empty vector (confirmed live: children=-1
// on a depth-9 scene dump with the Tech list open). Only called when
// `use_getElement` (p_list_getElement resolved AND the submenu's vtable
// checked in-library) is set. Falls back to a direct ScrollView child-
// vector walk (rc_begin/rc_end from resolve_row_container) only when
// getElement isn't available -- kept as a last-resort path, not expected to
// find real rows given the above (ScrollView's own children are empty; a
// nested container might still work by luck, so it's not removed outright).
static void battle_list_row_pos(int use_getElement, void *submenu_node,
                                 void **rc_begin, void **rc_end, int i, float *ox, float *oy) {
    *ox = NAN;
    *oy = NAN;
    if (use_getElement) {
        void *rownode = p_list_getElement(submenu_node, i);
        if (!plausible_ptr(rownode)) return;
        char tb[96];
        if (!type_name(rownode, tb, sizeof(tb))) return; // incoherent RTTI -> not a live object
        if (designzoom_screen_px(rownode, ox, oy)) return; // zoom active: exact screen px
        node_world_center(rownode, ox, oy); // leaves *ox/*oy untouched (still NaN) on failure
        return;
    }
    if (!rc_begin || (rc_begin + i) >= rc_end) return;
    void *rownode;
    if (!safe_read(rc_begin + i, &rownode, 8) || !plausible_ptr(rownode)) return;
    if (designzoom_screen_px(rownode, ox, oy)) return; // zoom active: exact screen px
    node_world_center(rownode, ox, oy); // leaves *ox/*oy untouched (still NaN) on failure
}

// Fallback-only (see battle_list_row_pos): given a resolved node whose
// direct children vector holds `want_count` or more entries, tries the node
// itself first, then (cocos2d-x ui::ScrollView wraps an inner container)
// its first child that has enough children of its own. Returns 1 and fills
// *out_begin/*out_end on success.
static int resolve_row_container(void *scrollview, int want_count, void ***out_begin, void ***out_end) {
    if (!scrollview || !vtable_in_libchrono(scrollview) || !p_node_getChildren) return 0;
    void *svvecp = p_node_getChildren(scrollview);
    void *svptrs[2];
    if (!safe_read(svvecp, svptrs, 16)) return 0;
    void **sb = (void **)svptrs[0], **se = (void **)svptrs[1];
    if (!plausible_any(sb) || !plausible_any(se) || se < sb || (se - sb) > 512) return 0;
    if ((int)(se - sb) >= want_count) {
        *out_begin = sb;
        *out_end = se;
        return 1;
    }
    for (void **c = sb; c < se; c++) {
        void *child;
        if (!safe_read(c, &child, 8)) continue;
        if (!vtable_in_libchrono(child) || !p_node_getChildren) continue;
        void *cvecp = p_node_getChildren(child);
        void *cptrs[2];
        if (!safe_read(cvecp, cptrs, 16)) continue;
        void **cb = (void **)cptrs[0], **ce = (void **)cptrs[1];
        if (!plausible_any(cb) || !plausible_any(ce) || ce < cb || (ce - cb) > 512) continue;
        if ((int)(ce - cb) >= want_count) {
            *out_begin = cb;
            *out_end = ce;
            return 1;
        }
    }
    return 0;
}

// Populates g_battle_list_kind/count/rows from whichever BattleTechMenu/
// BattleItemMenu direct child of `battle_node` is currently open. Clears the
// cache (kind=-1, count=0) when none or more-than-one is open, or on any
// validation failure -- matches nativeGetBattleList's "NULL when no submenu
// is open" contract.
// Resolves whichever BattleTechMenu/BattleItemMenu direct child of
// `battle_node` is currently open (_isOpen byte set) and has a live vtable.
// Returns the node and sets *kind (0 Tech, 1 Item); NULL when none, both
// (ambiguous -- spec: exactly one), or on any validation failure. GL thread.
static void *find_open_battle_list(void *battle_node, int *kind) {
    if (!battle_node || !p_node_getChildren) return NULL;
    void *vecp = p_node_getChildren(battle_node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return NULL;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin || (end - begin) > 512) return NULL;

    void *tech_node = NULL, *item_node = NULL;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (!safe_read(c, &child, 8)) continue;
        char tb[96];
        const char *tn = type_name(child, tb, sizeof(tb));
        if (!tn) continue;
        if (strcmp(tn, "N16nsBattleListMenu14BattleTechMenuE") == 0) tech_node = child;
        else if (strcmp(tn, "N16nsBattleListMenu14BattleItemMenuE") == 0) item_node = child;
    }

    int open_kind = -1;
    void *open_node = NULL;
    uint8_t isopen;
    if (tech_node && safe_read((uint8_t *)tech_node + BATTLELIST_ISOPEN, &isopen, 1) && isopen) {
        open_kind = 0;
        open_node = tech_node;
    }
    if (item_node && safe_read((uint8_t *)item_node + BATTLELIST_ISOPEN, &isopen, 1) && isopen) {
        if (open_kind != -1) return NULL;
        open_kind = 1;
        open_node = item_node;
    }
    if (open_kind == -1 || !open_node) return NULL;
    // Row reads (getElement call included) require a live vtable, not just a
    // coherent-looking one -- see vtable_in_libchrono's comment.
    if (!vtable_in_libchrono(open_node)) return NULL;
    *kind = open_kind;
    return open_node;
}

static void collect_battle_list(void *battle_node) {
    g_battle_list_kind = -1;
    g_battle_list_count = 0;
    int open_kind = -1;
    void *open_node = find_open_battle_list(battle_node, &open_kind);
    if (!open_node) return;

    uint64_t vbegin, vend;
    if (!safe_read((uint8_t *)open_node + BATTLELIST_VEC_BEGIN, &vbegin, 8)) return;
    if (!safe_read((uint8_t *)open_node + BATTLELIST_VEC_END, &vend, 8)) return;
    if (!plausible_any((void *)vbegin) || !plausible_any((void *)vend) || vend < vbegin) return;
    uint64_t nbytes = vend - vbegin;
    if (nbytes % BATTLELIST_ROW_STRIDE != 0) return;
    int count = (int)(nbytes / BATTLELIST_ROW_STRIDE);
    if (count < 0 || count > MAX_BATTLE_LIST_ROWS) return;

    // Preferred row-position path: BattleListMenuBase::getElement(int) --
    // already gated on isOpen (open_kind resolved above) and vtable_in_
    // libchrono(open_node) (checked above). Only fall back to the raw
    // ScrollView child-vector walk when getElement isn't resolvable, since
    // ui::ScrollView's overridden getChildren() means that walk normally
    // finds nothing (see battle_list_row_pos comment).
    int use_getElement = p_list_getElement != NULL;
    void **rc_begin = NULL, **rc_end = NULL;
    if (!use_getElement) {
        void *scrollview = NULL;
        safe_read((uint8_t *)open_node + BATTLELIST_SCROLLVIEW, &scrollview, 8);
        resolve_row_container(scrollview, count, &rc_begin, &rc_end); // leaves both NULL on failure
    }

    for (int i = 0; i < count; i++) {
        uint8_t rowbuf[BATTLELIST_ROW_STRIDE];
        BattleListRow *out = &g_battle_list_rows[i];
        if (!safe_read((uint8_t *)vbegin + (size_t)i * BATTLELIST_ROW_STRIDE, rowbuf, BATTLELIST_ROW_STRIDE)) {
            out->id = 0;
            out->usable = 0;
            out->extra = 0;
            out->x = NAN;
            out->y = NAN;
            continue;
        }
        int32_t id, extra;
        uint8_t usable;
        memcpy(&id, rowbuf + 0, 4);
        if (open_kind == 0) { // Tech: id, param, usable
            memcpy(&extra, rowbuf + 4, 4);
            usable = rowbuf[8];
        } else { // Item: id, usable, pad, count
            usable = rowbuf[4];
            memcpy(&extra, rowbuf + 8, 4);
        }
        out->id = id;
        out->usable = usable ? 1 : 0;
        out->extra = extra;
        battle_list_row_pos(use_getElement, open_node, rc_begin, rc_end, i, &out->x, &out->y);
    }

    g_battle_list_kind = open_kind;
    g_battle_list_count = count;

    if (open_kind != g_last_logged_list_kind || count != g_last_logged_list_count) {
        LOGI("battle-list: kind=%d count=%d first id=%d usable=%d pos=(%.1f,%.1f)",
             open_kind, count,
             count > 0 ? g_battle_list_rows[0].id : 0,
             count > 0 ? g_battle_list_rows[0].usable : 0,
             count > 0 ? g_battle_list_rows[0].x : 0.0f,
             count > 0 ? g_battle_list_rows[0].y : 0.0f);
        g_last_logged_list_kind = open_kind;
        g_last_logged_list_count = count;
    }
}

// Cached battle list submenu (Tech/Item), populated on the GL thread by
// nativeUpdateBattleFlag right after the battle toggle scan. Returns NULL
// when no submenu is open; otherwise a float array laid out as:
//   [kind, count, id0, usable0, extra0, x0, y0, id1, usable1, extra1, x1, y1, ...]
// kind is 0 (Tech) or 1 (Item); usable is 0.0/1.0; extra is the tech's param
// (cost) or the item's count, cast to float; x/y are worldspace pixels in
// the same space as nativeGetBattleToggles, or NaN when the row's on-screen
// button node couldn't be resolved (Java should skip tapping that row). Safe
// to call from any thread -- plain read of the cached array.
JNIEXPORT jfloatArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetBattleList(JNIEnv *env, jclass cls) {
    if (g_battle_list_kind < 0) return NULL;
    int count = g_battle_list_count;
    jfloatArray arr = (*env)->NewFloatArray(env, 2 + count * 5);
    if (!arr) return NULL;
    float buf[2 + MAX_BATTLE_LIST_ROWS * 5];
    buf[0] = (float) g_battle_list_kind;
    buf[1] = (float) count;
    for (int i = 0; i < count; i++) {
        buf[2 + i * 5 + 0] = (float) g_battle_list_rows[i].id;
        buf[2 + i * 5 + 1] = g_battle_list_rows[i].usable ? 1.0f : 0.0f;
        buf[2 + i * 5 + 2] = (float) g_battle_list_rows[i].extra;
        buf[2 + i * 5 + 3] = g_battle_list_rows[i].x;
        buf[2 + i * 5 + 4] = g_battle_list_rows[i].y;
    }
    (*env)->SetFloatArrayRegion(env, arr, 0, 2 + count * 5, buf);
    return arr;
}

// ---------------------------------------------------------------------------
// One-step select-and-commit of an open Tech/Item submenu row, driven through
// the game's own nsMenu::nsInput::Manager rather than a synthetic tap.
//
// Why a tap wasn't enough (RE record, 2026-09-16, from BattleListMenuBase::
// setup's input lambda @0x6e5f40): a row click reaches that lambda as
// EventType 0 (Click) with the row's index, and the lambda commits ONLY when
// the clicked index equals the manager's currently focused row (Manager+
// 0x364); any other row is merely focused (callback(SelectChanged=2, idx),
// setStateId, onSelectChanged, scroll) and needs a second click to commit.
// The focused row on open is the actor's last-used tech, so a tap on any
// other row -- same combo category or not -- appeared to "hang" on the
// panel. Combo category (single/dual/triple tabs) never enters the decision;
// updateComboTabFocus is purely visual.
//
// Commit = the menu's +0x370 std::function fired with nsBattleListMenu::
// EventType 0 (Decide). BattleMenu's receiver ignores the index argument on
// Decide and uses the row stored by the preceding SelectChanged (per-actor
// slots in ChronoCanvas), so the select step is mandatory, not cosmetic.
//
// Manager::sendCallback(EventType, int) is the exported entry that forwards
// to the lambda with no touch machinery, so: sendCallback(0, i) once when i
// isn't the focused row (select, cursor SE), then sendCallback(0, i) again
// (canSelect check, decide SE, Decide callback). Side effects are identical
// to two real taps. Manager offsets: +0x364 focused row (int32), +0x31d
// paused flag (u8, inferred from the click listener's guard). GL thread
// only. Returns 1 when the two calls were issued, 0 when anything didn't
// resolve (caller falls back to the tap path).
// ---------------------------------------------------------------------------
#define BATTLELIST_INPUT_MGR   0x340
#define INPUTMGR_FOCUSED_ROW   0x364
#define INPUTMGR_PAUSED        0x31d

JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeCommitBattleListRow(JNIEnv *env, jclass cls,
                                                                     jint idx) {
    if (!p_input_sendCallback || idx < 0) return JNI_FALSE;
    int kind = -1;
    void *menu = find_open_battle_list(g_battle_node, &kind);
    if (!menu) return JNI_FALSE;
    uint64_t vbegin = 0, vend = 0;
    if (!safe_read((uint8_t *)menu + BATTLELIST_VEC_BEGIN, &vbegin, 8)) return JNI_FALSE;
    if (!safe_read((uint8_t *)menu + BATTLELIST_VEC_END, &vend, 8)) return JNI_FALSE;
    if (vend < vbegin || (uint64_t)idx * BATTLELIST_ROW_STRIDE >= vend - vbegin) return JNI_FALSE;
    void *mgr = NULL;
    if (!safe_read((uint8_t *)menu + BATTLELIST_INPUT_MGR, &mgr, 8) || !plausible_ptr(mgr)
            || !vtable_in_libchrono(mgr)) {
        return JNI_FALSE;
    }
    uint8_t paused = 0;
    int32_t focused = -1;
    if (!safe_read((uint8_t *)mgr + INPUTMGR_PAUSED, &paused, 1) || paused) return JNI_FALSE;
    if (!safe_read((uint8_t *)mgr + INPUTMGR_FOCUSED_ROW, &focused, 4)) return JNI_FALSE;
    LOGI("battle-list: commit row %d (kind %d, focused %d)", idx, kind, focused);
    if (focused != idx) p_input_sendCallback(mgr, 0, idx); // focus it first
    p_input_sendCallback(mgr, 0, idx);                     // now decide
    return JNI_TRUE;
}

static int g_walk_count;
static int g_walk_cap_hit;
static void walk_node(void *node, int depth, int max_depth) {
    char tb[96], nb[64];
    if (g_walk_count > 2000) { g_walk_cap_hit = 1; return; }
    const char *tn = type_name(node, tb, sizeof(tb));
    if (!tn) return; // no coherent RTTI -> not a live object, don't call methods
    g_walk_count++;
    const char *nm = p_node_getName ? sso_cstr(p_node_getName(node), nb, sizeof(nb)) : "";
    int vis = p_node_isVisible ? p_node_isVisible(node) : -1;

    // Geometry via safe_read only -- see node_world_center comment above for
    // why we avoid calling engine methods (other than the getName/isVisible/
    // getChildren already used elsewhere) on nodes that may be mid-destruction.
    float pos[2] = {0, 0}, anc[2] = {0, 0}, csz[2] = {0, 0};
    int32_t tag = 0;
    int got_pos = safe_read((uint8_t *)node + NODE_POSITION, pos, 8);
    int got_anc = safe_read((uint8_t *)node + NODE_ANCHOR, anc, 8);
    int got_csz = safe_read((uint8_t *)node + NODE_CONTENT, csz, 8);
    int got_tag = safe_read((uint8_t *)node + NODE_TAG, &tag, 4);
    float wx = 0, wy = 0;
    int got_world = node_world_center(node, &wx, &wy);
    // opacity is intentionally not read here -- see NODE_TAG comment block
    // above for why the offset isn't confidently derivable.

    // cocos2d::Vector<Node*> wraps std::vector: {begin, end, cap}
    void *vecp = p_node_getChildren ? p_node_getChildren(node) : NULL;
    void *ptrs[2] = {0, 0};
    int child_ok = vecp && safe_read(vecp, ptrs, 16);
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (child_ok && (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512)) {
        child_ok = 0;
    }
    int child_count = child_ok ? (int)(end - begin) : -1;

    // cocos2d::Label string is intentionally not read here -- see the
    // comment above NODE_TAG for why _utf8Text's offset isn't confidently
    // derivable from CCLabel.h alone (multiple inheritance, no trusted
    // anchor to walk from).

    if (got_world) {
        LOGI("scene:%*s%p %s '%s' vis=%d pos=(%.1f,%.1f) size=(%.1f,%.1f) "
             "anchor=(%.2f,%.2f) tag=%d children=%d world=(%.1f,%.1f)",
             depth * 2, "", node, tn, nm, vis,
             got_pos ? pos[0] : 0.0f, got_pos ? pos[1] : 0.0f,
             got_csz ? csz[0] : 0.0f, got_csz ? csz[1] : 0.0f,
             got_anc ? anc[0] : 0.0f, got_anc ? anc[1] : 0.0f,
             got_tag ? tag : 0, child_count, wx, wy);
    } else {
        LOGI("scene:%*s%p %s '%s' vis=%d pos=(%.1f,%.1f) size=(%.1f,%.1f) "
             "anchor=(%.2f,%.2f) tag=%d children=%d world=?",
             depth * 2, "", node, tn, nm, vis,
             got_pos ? pos[0] : 0.0f, got_pos ? pos[1] : 0.0f,
             got_csz ? csz[0] : 0.0f, got_csz ? csz[1] : 0.0f,
             got_anc ? anc[0] : 0.0f, got_anc ? anc[1] : 0.0f,
             got_tag ? tag : 0, child_count);
    }

    if (depth >= max_depth || !child_ok) return;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (safe_read(c, &child, 8)) walk_node(child, depth + 1, max_depth);
    }
}

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSceneDump(JNIEnv *env, jclass cls, jint maxDepth) {
    void *scene = find_running_scene();
    if (!scene) { LOGI("scene: not found"); return; }
    g_walk_count = 0;
    g_walk_cap_hit = 0;
    walk_node(scene, 0, maxDepth);
    LOGI("scene: dump done, %d nodes%s", g_walk_count,
         g_walk_cap_hit ? " (cap hit)" : "");
}

// Small ring of recently-moved node addresses, so the off-screen-park log
// line fires once per node rather than every tick (tick runs at 700ms and
// these container nodes are long-lived, so this ring rarely wraps).
#define MOVED_RING_CAP 16
static void *g_moved_ring[MOVED_RING_CAP];
static int g_moved_ring_pos;
static int already_logged_move(void *node) {
    for (int i = 0; i < MOVED_RING_CAP; i++) {
        if (g_moved_ring[i] == node) return 1;
    }
    g_moved_ring[g_moved_ring_pos] = node;
    g_moved_ring_pos = (g_moved_ring_pos + 1) % MOVED_RING_CAP;
    return 0;
}

// WorldMenu (overworld Menu/Map buttons) re-asserts setVisible(true) every
// frame from the scene's own update -- a setVisible(false) here loses that
// per-frame war and the button never actually disappears. Parking the node's
// *position* far off-screen wins instead: nothing re-asserts position, and
// the node stays exactly as visible/invisible as the engine thinks (touch
// dispatch, layout, etc. all keep working normally), it's simply nowhere
// the camera or the touch hit-test can reach it. Only applied on the hide
// path (visible=false); the show path (visible=true, currently unused by any
// caller) intentionally leaves position alone since there is no
// previously-saved position to restore to.
#define OFFSCREEN_X -100000.0f
#define OFFSCREEN_Y -100000.0f

// Hide/show any node whose RTTI type name or node name contains `pat`.
static int g_hide_hits;
static void hide_walk(void *node, int depth, const char *pat, int visible) {
    char tb[96], nb[64];
    if (depth > 12) return;
    const char *tn = type_name(node, tb, sizeof(tb));
    if (!tn) return;
    const char *nm = p_node_getName ? sso_cstr(p_node_getName(node), nb, sizeof(nb)) : "";
    if (strstr(tn, pat) || (nm[0] && strstr(nm, pat))) {
        // Only call engine methods on nodes with coherent RTTI whose vtable
        // still points into libchrono.so's own mapping (see
        // vtable_in_libchrono comment above node_world_center) -- these
        // Field/World menu containers are stable scene children (unlike the
        // churning battle nodes that crashed on this check historically),
        // but the guard costs nothing and keeps the invariant uniform.
        if (vtable_in_libchrono(node)) {
            if (p_node_setVisible) { p_node_setVisible(node, visible); g_hide_hits++; }
            if (!visible && p_node_setPosition) {
                CCVec2 off = { OFFSCREEN_X, OFFSCREEN_Y };
                p_node_setPosition(node, &off);
                if (!already_logged_move(node)) {
                    LOGI("clean-ui: parked %s '%s' (%p) off-screen", tn, nm, node);
                }
            }
        }
        return;
    }
    void *vecp = p_node_getChildren(node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (safe_read(c, &child, 8)) hide_walk(child, depth + 1, pat, visible);
    }
}

JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetVisibleByPattern(JNIEnv *env, jclass cls,
                                                                    jstring jpat, jboolean visible) {
    const char *pat = (*env)->GetStringUTFChars(env, jpat, NULL);
    void *scene = find_running_scene();
    g_hide_hits = 0;
    if (scene) hide_walk(scene, 0, pat, visible);
    (*env)->ReleaseStringUTFChars(env, jpat, pat);
    return g_hide_hits;
}

// ---------------------------------------------------------------------------
// Frame-perfect enforcer: a per-rendered-frame GL-thread tick, queued from
// Java as a self-reposting Runnable (see GameState.startFrameEnforcer/
// FRAME_ENFORCER_TICK) via Cocos2dxGLSurfaceView.queueEvent -- C code here
// cannot queue GL runnables itself, only Java can. nativeStartFrameEnforcer
// is just an idempotent start-once gate so a repeat call from Java (e.g. a
// second attach) is a harmless no-op instead of stacking a second repost
// loop. The tick itself (nativeEnforceUiTick) is kept deliberately cheap:
// depth<=2 park sweep for FieldMenu/WorldMenu (a handful of nodes near the
// scene root, not a full tree walk like nativeSceneDump/hide_walk), plus,
// when in battle and enabled, a direct-children-only sweep of the battle
// node's command menus.
// ---------------------------------------------------------------------------

static int g_frame_enforcer_started;

JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeStartFrameEnforcer(JNIEnv *env, jclass cls) {
    if (g_frame_enforcer_started) return JNI_FALSE;
    g_frame_enforcer_started = 1;
    LOGI("frame enforcer: starting");
    return JNI_TRUE;
}

// FieldMenu/WorldMenu park sweep for the per-frame tick: same park action as
// hide_walk's hide path (setVisible false + offscreen setPosition, logged
// once per address via the same g_moved_ring), but shallow on purpose --
// depth 0 (scene) through depth 2 (grandchildren) only, matching
// node_or_children_is_battle's max_depth convention (a node AT max_depth is
// still checked, just not descended past).
static void enforce_park_walk(void *node, int depth, int max_depth) {
    char tb[96], nb[64];
    const char *tn = type_name(node, tb, sizeof(tb));
    if (!tn) return;
    const char *nm = p_node_getName ? sso_cstr(p_node_getName(node), nb, sizeof(nb)) : "";
    if (strstr(tn, "FieldMenu") || strstr(tn, "WorldMenu")
            || (nm[0] && (strstr(nm, "FieldMenu") || strstr(nm, "WorldMenu")))) {
        if (vtable_in_libchrono(node)) {
            if (p_node_setVisible) p_node_setVisible(node, 0);
            if (p_node_setPosition) {
                CCVec2 off = { OFFSCREEN_X, OFFSCREEN_Y };
                p_node_setPosition(node, &off);
            }
            if (!already_logged_move(node)) {
                LOGI("clean-ui: parked %s '%s' (%p) off-screen [enforcer]", tn, nm, node);
            }
        }
        return;
    }
    if (depth >= max_depth || !p_node_getChildren) return;
    void *vecp = p_node_getChildren(node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return;
    for (void **c = begin; c < end; c++) {
        void *child;
        if (safe_read(c, &child, 8)) enforce_park_walk(child, depth + 1, max_depth);
    }
}

// Ring of node addresses already handed to setCascadeOpacityEnabledRecursive,
// so that (expensive, and only needed once) call fires at most once per node
// -- separate from g_moved_ring since these are different nodes (battle
// command menus) hit by a different sweep.
#define OPACITY_RING_CAP 16
static void *g_opacity_ring[OPACITY_RING_CAP];
static int g_opacity_ring_pos;
static int already_cascade_set(void *node) {
    for (int i = 0; i < OPACITY_RING_CAP; i++) {
        if (g_opacity_ring[i] == node) return 1;
    }
    g_opacity_ring[g_opacity_ring_pos] = node;
    g_opacity_ring_pos = (g_opacity_ring_pos + 1) % OPACITY_RING_CAP;
    return 0;
}

// Battle top-UI hiding toggle (Java-settable, see nativeSetHideBattleUi).
// Defaults to enabled.
static int g_hide_battle_ui = 1;
// Set when the flag flips 1 -> 0 so enforce_battle_ui_hide runs one restore
// pass (setOpacity 255 on the same child set) instead of leaving the nodes
// blanked at whatever the last hiding tick left them at.
static int g_battle_ui_restore_pending = 0;

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetHideBattleUi(JNIEnv *env, jclass cls,
                                                                 jboolean hide) {
    int h = hide ? 1 : 0;
    if (g_hide_battle_ui && !h) g_battle_ui_restore_pending = 1;
    if (h != g_hide_battle_ui) LOGI("battle-ui: hide top UI -> %d", h);
    g_hide_battle_ui = h;
}

// Dev experiment hook: bit i (0-based) blanks direct child index i of
// g_battle_node's children vector, counted over every entry (including ones
// whose type_name lookup fails), regardless of type -- lets the user hide
// children one at a time to see what each one draws. We never restore
// opacity when a bit is cleared (this is a one-way dev hook, not a real
// toggle); reopening the affected menu or restarting battle is the reset.
static uint32_t g_battle_hide_mask = 0;

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetBattleHideMask(JNIEnv *env, jclass cls,
                                                                   jint mask) {
    uint32_t m = (uint32_t)mask;
    if (m != g_battle_hide_mask) {
        LOGI("battle-ui: hide mask changed 0x%08x -> 0x%08x", g_battle_hide_mask, m);
        g_battle_hide_mask = m;
    }
}

// Opacity (not visibility/position) hiding of the battle command menus:
// touch hit-testing and the controller cursor both need the real node graph
// untouched (visible, at its real position) for the game's own input/tap-
// injection targeting to keep working -- only the pixels are hidden. Direct
// children of g_battle_node only (no recursion). The top screen mirror
// composites its own HUD, so every plain-engine chrome node here is
// redundant and gets blanked:
//   - cocos2d::Menu (plain, non-Battle*)  -- Attack/Combo/Item command toggles
//   - cocos2d::RenderTexture              -- the baked SNES-style HUD sprite
//                                             (party HP/MP frame, portraits,
//                                             ATB bars)
//   - cocos2d::Node (exact, plain engine) -- the HP/MP number label group
//   - cocos2d::Label (exact)              -- the "Attack"/"Tech"/"Item" text
// The nsBattleListMenu::BattleTechMenu / BattleItemMenu submenus (and
// anything else with "Battle" in its RTTI name) are excluded by default: we
// don't mirror their list contents on the bottom screen yet, so hiding them
// would leave tech/item selection invisible everywhere. Damage numbers and
// the target cursor live outside this set and are unaffected. Once
// nativeGetBattleList's mirror is wired up on the Java side,
// nativeSetHideBattleSubmenus(true) opts the two list menus into hiding too
// (see g_hide_battle_submenus below).
// The matching node gets cascade-opacity enabled (so setOpacity below
// actually propagates to children instead of only dimming the container),
// then setOpacity(0) applied EVERY tick, since the game may reassert its own
// opacity whenever the menu (re)opens.

// Java-settable opt-in (see nativeSetHideBattleSubmenus) to also hide the
// BattleTechMenu/BattleItemMenu submenu nodes once their contents are
// mirrored via nativeGetBattleList. Defaults to disabled -- see comment
// above should_hide_battle_child.
static int g_hide_battle_submenus = 0;

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetHideBattleSubmenus(JNIEnv *env, jclass cls,
                                                                       jboolean hide) {
    g_hide_battle_submenus = hide ? 1 : 0;
}

// ---------------------------------------------------------------------------
// Battle results phase: once every enemy is dead, the game draws "Earned N
// EXP/TP/item" message windows into the same RenderTexture/Node/Label
// children enforce_battle_ui_hide blanks every tick below -- so without this
// the player sees a black battle screen with no results text and it looks
// stalled. battle_results_phase() detects that state from the live actor
// array (same pointer chase as nativeReadBattleActors: g_battle_node ->
// +0x320 SceneBattle -> +0x68 chara array, stride 0x80/slot, u16 curHP at
// +0x03, u16 maxHP at +0x05, party in slots 0-2, enemies in slots 3+), so
// enforce_battle_ui_hide can stop blanking (and actively restore opacity on)
// those specific child types while still hiding the battle cocos2d::Menu,
// which has nothing useful to show post-victory. Local offset/stride
// constants (not the BTLCHARA_* ones below, which are defined further down
// the file, after this point -- statics/macros must precede use in C).
// ---------------------------------------------------------------------------

#define BTLRES_CHARA_OFFSET  0x68
#define BTLRES_ACTOR_STRIDE  0x80
#define BTLRES_ACTOR_SLOTS   10
#define BTLRES_CURHP_OFFSET  0x03
#define BTLRES_MAXHP_OFFSET  0x05
#define BTLRES_PARTY_SLOTS   3 // slots 0-2 are party; 3+ are enemies

static int g_results_unhide = 0;
static int g_battle_results_phase; // current per-tick predicate value, read by enforce_battle_ui_hide
static int g_battle_results_was;   // previous value, for edge-triggered enter/leave logging

// True iff the live actor array shows at least one enemy slot (index >=
// BTLRES_PARTY_SLOTS) with maxHP>0 was observed, and every such enemy slot
// has curHP==0 (i.e. the battle is won and results are pending). False
// whenever any link in the safe_read chain is unreadable, or no enemy slot
// has been populated yet -- the latter guards against a false positive at
// battle start, before the array fills in (an all-zero fresh array would
// otherwise read as "every enemy at 0 HP").
static int battle_results_phase(void) {
    if (!g_battle_node) return 0;
    uint8_t *sb = NULL;
    if (!safe_read((uint8_t *)g_battle_node + 0x320, &sb, sizeof(sb)) || !plausible_any(sb)) {
        return 0;
    }
    uint8_t *chara_ptr = NULL;
    if (!safe_read(sb + BTLRES_CHARA_OFFSET, &chara_ptr, sizeof(chara_ptr))
            || !plausible_any(chara_ptr)) {
        return 0;
    }

    int saw_enemy = 0;
    for (int i = BTLRES_PARTY_SLOTS; i < BTLRES_ACTOR_SLOTS; i++) {
        uint8_t *slot = chara_ptr + (size_t)i * BTLRES_ACTOR_STRIDE;
        uint16_t curHp, maxHp;
        if (!safe_read(slot + BTLRES_CURHP_OFFSET, &curHp, sizeof(curHp))) return 0;
        if (!safe_read(slot + BTLRES_MAXHP_OFFSET, &maxHp, sizeof(maxHp))) return 0;
        if (maxHp == 0) continue; // slot not present (no enemy here)
        saw_enemy = 1;
        if (curHp != 0) return 0; // still-living enemy -- not results phase
    }
    return saw_enemy;
}

// True for the specific child node types that results-phase message windows
// draw into (RenderTexture cell layer, plain Node, Label) -- these are
// exempted from the blanking loop below (and actively restored to opacity
// 255) while battle_results_phase() holds. cocos2d::Menu is deliberately not
// included here: it has nothing useful to show post-victory and stays
// hidden.
static int is_battle_results_child(const char *tn) {
    if (!tn) return 0;
    return strcmp(tn, "N7cocos2d13RenderTextureE") == 0 ||
           strcmp(tn, "N7cocos2d4NodeE") == 0 ||
           strcmp(tn, "N7cocos2d5LabelE") == 0;
}

static int is_battle_submenu_child(const char *tn) {
    return tn && (strcmp(tn, "N16nsBattleListMenu14BattleTechMenuE") == 0 ||
                  strcmp(tn, "N16nsBattleListMenu14BattleItemMenuE") == 0);
}

static int should_hide_battle_child(const char *tn) {
    if (!tn) return 0;
    if (g_hide_battle_submenus && is_battle_submenu_child(tn)) return 1;
    if (strstr(tn, "Battle")) return 0;
    if (strstr(tn, "cocos2d") && strstr(tn, "4MenuE")) return 1;
    if (strcmp(tn, "N7cocos2d13RenderTextureE") == 0) return 1;
    if (strcmp(tn, "N7cocos2d4NodeE") == 0) return 1;
    if (strcmp(tn, "N7cocos2d5LabelE") == 0) return 1;
    return 0;
}

static void enforce_battle_ui_hide(void) {
    // Computed every tick regardless of the checks below, so entering/
    // leaving results phase is logged (and g_battle_results_phase stays
    // current for the child loop) even on a tick where the rest of this
    // function bails early.
    int results_phase = battle_results_phase();
    if (results_phase != g_battle_results_was) {
        LOGI("battle-ui: results phase %s", results_phase ? "entered" : "left");
        g_battle_results_was = results_phase;
    }
    g_battle_results_phase = results_phase;

    // One-shot restore pass when hiding was just switched off (dev toggle):
    // walk the same child set and put opacity back to 255. Restore is
    // retried every tick until a battle node is actually present, so
    // toggling outside battle still takes effect at the next fight.
    int restore = !g_hide_battle_ui && g_battle_ui_restore_pending;
    if ((!g_hide_battle_ui && !restore) || !g_battle_node
            || !vtable_in_libchrono(g_battle_node) || !p_node_getChildren) {
        return;
    }
    if (restore) g_battle_ui_restore_pending = 0;
    void *vecp = p_node_getChildren(g_battle_node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return;
    void **begin = (void **)ptrs[0], **end = (void **)ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return;
    int idx = -1;
    for (void **c = begin; c < end; c++) {
        idx++;
        void *child;
        if (!safe_read(c, &child, 8)) continue;
        char tb[96];
        const char *tn = type_name(child, tb, sizeof(tb));
        // The restore pass always covers the submenu nodes too, since the
        // caller may have cleared g_hide_battle_submenus in the same breath.
        int hide_type = should_hide_battle_child(tn)
                || (restore && is_battle_submenu_child(tn));
        // Dev hook: also hide direct child index `idx` when its bit is set
        // in g_battle_hide_mask, regardless of type -- see
        // nativeSetBattleHideMask above.
        int mask_hit = idx >= 0 && idx < 32 && (g_battle_hide_mask & (1u << idx));
        if (!hide_type && !mask_hit) continue;
        if (!vtable_in_libchrono(child)) continue;
        // Cascade must be (re)enabled EVERY tick, not once per node: the
        // toggles swap in freshly created child sprites each time the menu
        // opens, and children born after a one-shot cascade call render at
        // full opacity (observed live: window frames and labels stayed
        // visible while interiors faded). The recursive call is cheap at
        // this subtree size; the ring now only gates the log line.
        if (p_setCascadeOpacityEnabledRecursive) {
            p_setCascadeOpacityEnabledRecursive(child, 1);
            if (!already_cascade_set(child)) {
                LOGI("battle-ui: cascade-opacity enabled on %s (%p)", tn ? tn : "?", child);
            }
        }
        // Results phase: the RenderTexture/Node/Label children are where the
        // "Earned N EXP/TP/item" windows get drawn, so unblank (and actively
        // restore, since the blanking loop above already forced them to 0 on
        // prior ticks) instead of re-blanking. cocos2d::Menu (hide_type from
        // the "4MenuE" check above) is not in is_battle_results_child, so it
        // still falls through to the setOpacity(0) below and stays hidden.
        // Results-phase unhide is OFF: the Earned EXP/TP/G windows are now
        // mirrored on the bottom screen from the battle work struct (see
        // nativeGetBattleResults), so the cell layer stays blanked and the
        // party HP box never reappears. Flip g_results_unhide to restore.
        if (restore || (g_results_unhide && g_battle_results_phase
                        && is_battle_results_child(tn))) {
            if (p_node_setOpacity) p_node_setOpacity(child, 255);
            continue;
        }
        if (p_node_setOpacity) p_node_setOpacity(child, 0);
    }
}

// ---------------------------------------------------------------------------
// Design zoom, part 2: per-scene canvas modes. See part 1 (above
// nativeSetPixelGraphics) for the layout facts this relies on.
//
// Mechanism:
//  1. SceneManager::create(int,int) @0x644498 is the one factory every game
//     scene goes through (title, menus, field, world, shop, ...); it is
//     called via a JUMP_SLOT, so a GOT hook on it switches the canvas to
//     STOCK before any scene is built. FieldScene::createScene @0x755b58
//     and WorldScene::createScene @0x782e5c (both called from inside
//     SceneManager::create through their own JUMP_SLOTs) then switch to the
//     FIELD / WORLD canvas before their scene is built. Every scene is
//     therefore constructed under the canvas it will be shown on, and the
//     layout globals (ctr::x_offset & co.) are updated with each switch, so
//     FieldMap::init reads the right visible height, makeField/BattleMenu/
//     MsgWindow read the right x_offset, and so on.
//  2. Director::setNextScene (post-swap) and the per-frame tick classify the
//     running scene by the class of its layer (WorldScene / FieldScene /
//     other) and switch the canvas to match -- this is what handles a pop
//     back to an existing field/world scene from a pushed menu scene.
//  3. World root re-centre: WorldMap::Init2 places the "worldmap" root at
//     y = visibleH - 224, i.e. anchored to the TOP of the canvas, with the
//     party at a fixed root position -- so under a taller canvas all the
//     extra rows appear below the party. Right after WorldScene::createScene
//     the root is moved down by (H - baseH)/2, which centres map, sprites
//     and everything else hanging off it together. (The field root is at
//     y = 0 and FieldMap places the SNES frame's top row at the top of the
//     canvas: at the 7/6 field zoom that is exactly the full 224-row frame,
//     so no shift is needed there.)
//  4. FieldMap::setScrollLimit(const MapInfo&) @0x570c90 (JUMP_SLOT, called
//     from FieldMap::load) computes the horizontal clamp from a literal 44
//     (the stock x_offset) instead of ctr::x_offset, so under a wider canvas
//     the camera could show 25 SNES px of black past a map's left/right
//     edge; the hook tightens min.x/max.x by (x_offset - 44)*256/480 after
//     the real call. The vertical limits already derive from the visible
//     size; a debug tune (g_dz_field_ylim_*) is provided in case they need
//     a nudge on device. (An earlier WorldMap::setScroll camera nudge is
//     gone: shifting the camera moves the map under the fixed party sprite;
//     the root move above is the right lever.)
// ---------------------------------------------------------------------------

enum { DZ_STOCK = 0, DZ_WORLD = 1, DZ_FIELD = 2 };

// Node member offsets used here (from the setters' disassembly, v2.1.5).
#define NODE_SCALEX       0x44
#define NODE_SCALEY       0x48
#define NODE_IGNOREANCHOR 0x1fa

static const char *dz_mode_name(int m) {
    return m == DZ_WORLD ? "world" : m == DZ_FIELD ? "field" : "stock";
}

static float dz_mode_zoom(int m) {
    if (m == DZ_WORLD) return g_dz_zoom_world;
    if (m == DZ_FIELD) {
        // The field zoom exists to show the full 224-row SNES frame, which
        // is a 373.33 pt tall canvas (320 * 7/6). Screens wider than 16:9
        // start from a taller stock canvas (340 pt on 20:9), so the same
        // 7/6 would overshoot the frame: cap at the height that reaches it.
        float z = g_dz_zoom_field;
        if (g_designzoom_base_captured && g_designzoom_base_h > 0.0f) {
            float full = (320.0f * 7.0f / 6.0f) / g_designzoom_base_h;
            if (full < 1.0f) full = 1.0f;
            if (z > full) z = full;
        }
        return z;
    }
    return 1.0f;
}

// libchrono's boot-derived layout globals (part 1's comment), resolved by
// name; their boot values are captured on the first canvas switch, which
// always happens after AppDelegate wrote them and before anything else does
// (AppDelegate is their only writer).
static float   *g_dz_x_offset;        // ctr::x_offset
static int32_t *g_dz_x_base_offset;   // ctr::x_base_offset
static float   *g_dz_gameArea;        // ctr::gameArea (Rect: x, y, w, h)
static float    g_dz_boot_x_offset;
static float    g_dz_boot_gameArea[4];
static int      g_dz_boot_captured;

static int dz_resolve_layout_globals(void) {
    if (g_dz_x_offset && g_dz_x_base_offset && g_dz_gameArea) return 1;
    void *h = dlopen("libchrono.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) return 0;
    g_dz_x_offset = (float *) dlsym(h, "_ZN3ctr8x_offsetE");
    g_dz_x_base_offset = (int32_t *) dlsym(h, "_ZN3ctr13x_base_offsetE");
    g_dz_gameArea = (float *) dlsym(h, "_ZN3ctr8gameAreaE");
    if (!g_dz_x_offset || !g_dz_x_base_offset || !g_dz_gameArea) {
        LOGE("design-zoom: layout globals unresolved (x_offset=%p x_base_offset=%p gameArea=%p)",
             (void *) g_dz_x_offset, (void *) g_dz_x_base_offset, (void *) g_dz_gameArea);
        return 0;
    }
    return 1;
}

// Re-derives the three layout globals for a w x h canvas the way AppDelegate
// derived them for the base canvas: x_offset grows by half the width delta,
// gameArea's origin by half of both deltas (it stays 568x320 and centred),
// x_base_offset = 156 - x_offset as in the original (fcvtzs).
static void dz_apply_layout_globals(float w, float h) {
    if (!dz_resolve_layout_globals()) return;
    if (!g_dz_boot_captured) {
        g_dz_boot_x_offset = *g_dz_x_offset;
        memcpy(g_dz_boot_gameArea, g_dz_gameArea, sizeof(g_dz_boot_gameArea));
        g_dz_boot_captured = 1;
        LOGI("design-zoom: boot layout globals: x_offset=%.2f x_base_offset=%d gameArea=(%.1f,%.1f,%.1f,%.1f)",
             (double) g_dz_boot_x_offset, (int) *g_dz_x_base_offset,
             (double) g_dz_boot_gameArea[0], (double) g_dz_boot_gameArea[1],
             (double) g_dz_boot_gameArea[2], (double) g_dz_boot_gameArea[3]);
    }
    float dx = (w - g_designzoom_base_w) * 0.5f;
    float dy = (h - g_designzoom_base_h) * 0.5f;
    float xo = g_dz_boot_x_offset + dx;
    *g_dz_x_offset = xo;
    *g_dz_x_base_offset = (int32_t) (156.0f - xo);
    g_dz_gameArea[0] = g_dz_boot_gameArea[0] + dx;
    g_dz_gameArea[1] = g_dz_boot_gameArea[1] + dy;
    LOGI("design-zoom: layout globals for %.1fx%.1f: x_offset=%.2f x_base_offset=%d gameArea.xy=(%.1f,%.1f)",
         (double) w, (double) h, (double) xo, (int) *g_dz_x_base_offset,
         (double) g_dz_gameArea[0], (double) g_dz_gameArea[1]);
}

// Switches the live canvas to `mode`'s size (base * that mode's zoom) and
// updates the layout globals. GL thread only. No-op when the feature is off,
// before the boot capture, or when already in that mode. A mode whose zoom
// is 1.0 is the stock canvas.
static void designzoom_set_mode(int mode, const char *why) {
    if (!designzoom_enabled()) return;
    if (!g_designzoom_base_captured || !p_designzoom_real || !g_designzoom_thiz) return;
    if (dz_mode_zoom(mode) == 1.0f) mode = DZ_STOCK;
    if (mode == g_designzoom_mode) return;
    float zoom = dz_mode_zoom(mode);
    float w = g_designzoom_base_w * zoom;
    float h = g_designzoom_base_h * zoom;
    p_designzoom_real(g_designzoom_thiz, w, h, g_designzoom_base_policy);
    g_designzoom_mode = mode;
    dz_apply_layout_globals(w, h);
    float lw, lh;
    designzoom_live_size(&lw, &lh);
    LOGI("design-zoom: mode %s (%s): canvas %.1fx%.1f (GLView now %.1fx%.1f)",
         dz_mode_name(mode), why ? why : "?", (double) w, (double) h, (double) lw, (double) lh);
}

// Which canvas a running Scene wants: WorldScene layer -> world, FieldScene
// layer -> field, anything else -> stock. A cocos2d TransitionScene (none
// seen in this game, SceneManager uses Director::pushScene directly, but
// be safe) keeps the current mode. Depth-2 RTTI search: Scene -> layer.
static int designzoom_classify_scene(void *scene) {
    char tb[96];
    if (!scene) return g_designzoom_mode;
    const char *tn = type_name(scene, tb, sizeof(tb));
    if (tn && strstr(tn, "Transition")) return g_designzoom_mode;
    if (find_node_by_type(scene, "WorldScene", 2)) return DZ_WORLD;
    if (find_node_by_type(scene, "FieldScene", 2)) return DZ_FIELD;
    return DZ_STOCK;
}

// Direct child of `node` whose cocos2d name equals `name`, or NULL.
static void *dz_find_child_named(void *node, const char *name) {
    if (!node || !p_node_getChildren || !p_node_getName) return NULL;
    void *vecp = p_node_getChildren(node);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return NULL;
    void **begin = (void **) ptrs[0], **end = (void **) ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return NULL;
    for (void **c = begin; c < end; c++) {
        void *child;
        char nb[64];
        if (!safe_read(c, &child, 8) || !plausible_ptr(child)) continue;
        if (!vtable_in_libchrono(child)) continue;
        const char *nm = sso_cstr(p_node_getName(child), nb, sizeof(nb));
        if (nm[0] && strcmp(nm, name) == 0) return child;
    }
    return NULL;
}

// Node::setPosition(float,float) through the object's own vtable (slot
// 0xc8, see the Node vtable map in NOTES.md).
static void dz_node_set_position(void *node, float x, float y) {
    void **vt;
    if (!safe_read(node, &vt, 8) || !plausible_ptr(vt)) return;
    void (*setpos)(void *, float, float);
    if (!safe_read(vt + (0xc8 / 8), &setpos, 8) || !setpos) return;
    setpos(node, x, y);
}

// Both FieldScene::init (0x755e40) and WorldScene::init (0x7830d8) add a
// black cocos2d::LayerColor of 1136x360 pt at (-x_base_offset, 0) -- the
// fade-to-black layer. 360 pt covers the stock 320 pt canvas with margin
// but not a taller one (the fade left a strip at the top). Stretch every
// LayerColor child of the scene's layer that is exactly 360 pt tall to the
// live canvas height (Node::setContentSize, vtable+0x160, LayerColor
// overrides it and rebuilds its quad).
static void dz_fix_fade_layers(void *scene, const char *layer_type, const char *why) {
    if (!scene || !p_node_getChildren) return;
    void *layer = find_node_by_type(scene, layer_type, 2);
    if (!layer) return;
    float w, h;
    designzoom_live_size(&w, &h);
    if (h <= g_designzoom_base_h) return;
    void *vecp = p_node_getChildren(layer);
    void *ptrs[2];
    if (!safe_read(vecp, ptrs, 16)) return;
    void **begin = (void **) ptrs[0], **end = (void **) ptrs[1];
    if (!plausible_any(begin) || !plausible_any(end) || end < begin
            || (end - begin) > 512) return;
    for (void **c = begin; c < end; c++) {
        void *child;
        char tb[96];
        if (!safe_read(c, &child, 8) || !plausible_ptr(child)) continue;
        if (!vtable_in_libchrono(child)) continue;
        const char *tn = type_name(child, tb, sizeof(tb));
        if (!tn || !strstr(tn, "LayerColor")) continue;
        float cs[2];
        if (!safe_read((uint8_t *) child + NODE_CONTENT, cs, 8)) continue;
        if (cs[1] != 360.0f) continue;
        void **vt;
        if (!safe_read(child, &vt, 8) || !plausible_ptr(vt)) continue;
        void (*setContentSize)(void *, const CCSize *);
        if (!safe_read(vt + (0x160 / 8), &setContentSize, 8) || !setContentSize) continue;
        CCSize ns = { cs[0] + 16.0f, h + 40.0f };
        setContentSize(child, &ns);
        float lp[2];
        if (safe_read((uint8_t *) child + NODE_POSITION, lp, 8)) dz_node_set_position(child, lp[0] - 8.0f, lp[1]);
        LOGI("design-zoom: %s fade layer %p (%s) %.0fx%.0f -> %.0fx%.0f", layer_type, child, why,
             (double) cs[0], (double) cs[1], (double) ns.w, (double) ns.h);
    }
}

// Mechanism 3: move the freshly built world root down by half the canvas
// height delta so the party (at a fixed root position) is centred.
static void dz_fix_world_root(void *scene, const char *why) {
    if (g_designzoom_mode != DZ_WORLD || !scene) return;
    float w, h;
    designzoom_live_size(&w, &h);
    float dy = (h - g_designzoom_base_h) * 0.5f;
    if (dy == 0.0f) return;
    void *wm = wm_resolve(scene);
    if (!wm) {
        LOGE("design-zoom: world root re-centre (%s): WorldMap not found under scene %p", why, scene);
        return;
    }
    void *root = dz_find_child_named(wm, "worldmap");
    if (!root) {
        LOGE("design-zoom: world root re-centre (%s): no child named 'worldmap' under WorldMap %p",
             why, wm);
        return;
    }
    float pos[2];
    if (!safe_read((uint8_t *) root + NODE_POSITION, pos, 8)) return;
    dz_node_set_position(root, pos[0], pos[1] - dy);
    LOGI("design-zoom: world root %p (%s) moved (%.2f,%.2f) -> (%.2f,%.2f) (dy=%.2f, canvas %.1fx%.1f)",
         root, why, (double) pos[0], (double) pos[1], (double) pos[0], (double) (pos[1] - dy),
         (double) dy, (double) w, (double) h);
    // The haze: WorldMap::initWeatherMap @0x60804c builds a 256-row tile
    // grid in a node named "weather"/"weather2" under WorldMap itself (not
    // the root), at (0,0) scaled (1.875 or 2.34, 1.6667) -- 427 pt tall, so
    // a canvas taller than that shows a clear band at the top. Stretch its Y
    // scale to cover the canvas (nodes are children of WorldMap, so this
    // is screen-space and independent of the root move).
    static const char *const weather_names[] = { "weather", "weather2" };
    for (size_t i = 0; i < sizeof(weather_names) / sizeof(weather_names[0]); i++) {
        void *wn = dz_find_child_named(wm, weather_names[i]);
        if (!wn) continue;
        float sc[2];
        if (!safe_read((uint8_t *) wn + NODE_SCALEX, sc, 8)) continue;
        // Measured 2026-09-16: the tile band's top sits at ~207 node rows
        // (WorldMap::update wraps the 2-row tiles inside a fixed window), so
        // scale so that 200 rows reach the top of the canvas.
        float need = h / 200.0f;
        if (need <= sc[1]) continue;
        void **vt;
        if (!safe_read(wn, &vt, 8) || !plausible_ptr(vt)) continue;
        void (*setScaleY)(void *, float);
        if (!safe_read(vt + (0x60 / 8), &setScaleY, 8) || !setScaleY) continue; // Node::setScaleY
        setScaleY(wn, need);
        LOGI("design-zoom: weather node '%s' %p scaleY %.4f -> %.4f", weather_names[i], wn,
             (double) sc[1], (double) need);
    }
}

// ---- GOT hooks ------------------------------------------------------------

// Generic JUMP_SLOT hook installer (same pattern as the pixel-gfx hooks:
// resolve the real function, find libchrono's GOT slot for it, verify the
// slot still holds the linker-relocated address, swap in the hook).
static int dz_install_got_hook(const char *sym, void *hook, void **real_out,
                               uintptr_t **slot_out, uintptr_t *orig_val, int *orig_saved) {
    if (*slot_out) return 1;
    void *h = dlopen("libchrono.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) {
        LOGE("design-zoom: hook %s: libchrono.so not loaded yet", sym);
        return 0;
    }
    void *real = dlsym(h, sym);
    if (!real) {
        LOGE("design-zoom: hook %s: symbol not found", sym);
        return 0;
    }
    Dl_info info;
    if (!dladdr(real, &info) || !info.dli_fbase) {
        LOGE("design-zoom: hook %s: dladdr failed", sym);
        return 0;
    }
    uintptr_t *slot = pixel_find_jump_slot((uint8_t *) info.dli_fbase, sym);
    if (!slot) {
        LOGE("design-zoom: hook %s: no GOT slot", sym);
        return 0;
    }
    if (*slot != (uintptr_t) real) {
        LOGE("design-zoom: hook %s: GOT slot %p holds %p, expected %p -- skipping",
             sym, (void *) slot, (void *) *slot, real);
        return 0;
    }
    *real_out = real;
    *slot_out = slot;
    pixel_patch_slot(slot, orig_val, orig_saved, (uintptr_t) hook, 1);
    LOGI("design-zoom: hook %s installed at slot %p (real %p)", sym, (void *) slot, real);
    return 1;
}

#define DZ_HOOK_STATE(name) \
    static uintptr_t *g_dz_##name##_slot; \
    static uintptr_t  g_dz_##name##_orig; \
    static int        g_dz_##name##_saved;

// Set by the SceneManager::create hook, cleared by the setNextScene hook:
// while a freshly built scene is waiting to be swapped in, the per-frame
// tick must not "correct" the canvas back to the still-running old scene's
// mode (that would lay the old scene's last frame out wrong and, worse,
// flip the canvas twice per transition). Expires after a while as a safety
// net in case a created scene is never swapped in.
static int g_dz_factory_pending;

// 1. SceneManager::create(int id, int arg): stock before any scene is built.
typedef void *(*dz_scenemanager_create_fn)(void *, void *, void *);
static dz_scenemanager_create_fn p_dz_scenemanager_create;
DZ_HOOK_STATE(smcreate)
static void *hooked_SceneManager_create(void *a, void *b, void *c) {
    LOGI("design-zoom: SceneManager::create(id=%d, arg=%d)", (int) (intptr_t) a, (int) (intptr_t) b);
    designzoom_set_mode(DZ_STOCK, "SceneManager::create");
    g_dz_factory_pending = 120;
    return p_dz_scenemanager_create ? p_dz_scenemanager_create(a, b, c) : NULL;
}

// 1b. FieldScene::createScene(): field canvas before FieldMap::init runs.
typedef void *(*dz_createscene_fn)(void);
static dz_createscene_fn p_dz_fieldscene_create;
DZ_HOOK_STATE(fieldcreate)
static void *hooked_FieldScene_createScene(void) {
    designzoom_set_mode(DZ_FIELD, "FieldScene::createScene");
    void *scene = p_dz_fieldscene_create ? p_dz_fieldscene_create() : NULL;
    LOGI("design-zoom: FieldScene::createScene -> scene %p under mode %s", scene,
         dz_mode_name(g_designzoom_mode));
    if (g_designzoom_mode == DZ_FIELD) dz_fix_fade_layers(scene, "FieldScene", "createScene");
    return scene;
}

// 1c. WorldScene::createScene(): world canvas before WorldMap::Init2 runs,
// then the root re-centre (mechanism 3).
static dz_createscene_fn p_dz_worldscene_create;
DZ_HOOK_STATE(worldcreate)
static void *hooked_WorldScene_createScene(void) {
    designzoom_set_mode(DZ_WORLD, "WorldScene::createScene");
    void *scene = p_dz_worldscene_create ? p_dz_worldscene_create() : NULL;
    LOGI("design-zoom: WorldScene::createScene -> scene %p under mode %s", scene,
         dz_mode_name(g_designzoom_mode));
    dz_fix_world_root(scene, "createScene");
    if (g_designzoom_mode == DZ_WORLD) dz_fix_fade_layers(scene, "WorldScene", "createScene");
    return scene;
}

// 2. Director::setNextScene() (no args; swaps _runningScene = _nextScene):
// classify the new running scene after the swap. Catches every transition
// API (replace/push/pop/runWithScene all funnel through it).
typedef void (*dz_setnextscene_fn)(void *);
static dz_setnextscene_fn p_dz_setnextscene;
DZ_HOOK_STATE(nextscene)
static void *g_designzoom_scene_ptr;   // last running Scene seen
static void hooked_Director_setNextScene(void *thiz) {
    if (p_dz_setnextscene) p_dz_setnextscene(thiz);
    g_dz_factory_pending = 0;
    if (!designzoom_enabled() || !g_designzoom_base_captured) return;
    void *scene = find_running_scene();
    if (!scene) return;
    char tb[96];
    const char *tn = type_name(scene, tb, sizeof(tb));
    int mode = designzoom_classify_scene(scene);
    LOGI("design-zoom: setNextScene -> scene %p (%s) wants %s (current %s)", scene,
         tn ? tn : "?", dz_mode_name(mode), dz_mode_name(g_designzoom_mode));
    g_designzoom_scene_ptr = scene;
    designzoom_set_mode(mode, "setNextScene");
}

// 4. FieldMap::setScrollLimit(const MapInfo&): widen-aware horizontal clamp.
// FieldMap layout (v2.1.5): +0x330/+0x334 map size in SNES px, +0x34c
// visible rows, +0x350/+0x358/+0x360 the three layers' scroll Vec2s,
// +0x378 clamp min Vec2, +0x380 clamp max Vec2.
typedef void (*dz_setscrolllimit_fn)(void *, const void *);
static dz_setscrolllimit_fn p_dz_setscrolllimit;
DZ_HOOK_STATE(scrolllimit)
static void hooked_FieldMap_setScrollLimit(void *fm, const void *mapinfo) {
    if (p_dz_setscrolllimit) p_dz_setscrolllimit(fm, mapinfo);
    uint8_t *f = (uint8_t *) fm;
    int32_t mapw = 0, maph = 0, visrows = 0, mapid = 0;
    float lim[4];
    safe_read(f + 0x330, &mapw, 4);
    safe_read(f + 0x334, &maph, 4);
    safe_read(f + 0x34c, &visrows, 4);
    safe_read(f + 0x32c, &mapid, 4);
    if (!safe_read(f + 0x378, lim, sizeof(lim))) return;
    float minx = lim[0], miny = lim[1], maxx = lim[2], maxy = lim[3];
    float dxu = 0.0f;
    if (g_designzoom_mode == DZ_FIELD && g_dz_x_offset && g_dz_boot_captured) {
        // setScrollLimit's own s0 = (44 - originX)*256/480 assumed the stock
        // x_offset; the extra canvas width in SNES px is what it misses.
        dxu = (*g_dz_x_offset - g_dz_boot_x_offset) * 256.0f / 480.0f;
    }
    float ylo = g_dz_field_ylim_lo, yhi = g_dz_field_ylim_hi;
    if (g_designzoom_mode == DZ_FIELD && (dxu != 0.0f || ylo != 0.0f || yhi != 0.0f)) {
        float nminx = minx + dxu, nmaxx = maxx - dxu;
        if (nminx > nmaxx) nminx = nmaxx = (nminx + nmaxx) * 0.5f;  // same midpoint rule as the original
        float nminy = miny + ylo, nmaxy = maxy + yhi;
        if (nminy > nmaxy) nminy = nmaxy = (nminy + nmaxy) * 0.5f;
        plain_write_f32(f + 0x378, nminx);
        plain_write_f32(f + 0x37c, nminy);
        plain_write_f32(f + 0x380, nmaxx);
        plain_write_f32(f + 0x384, nmaxy);
        // Re-clamp the three layer scroll vectors the original clamped.
        for (int off = 0x350; off <= 0x360; off += 8) {
            float v[2];
            if (!safe_read(f + off, v, 8)) continue;
            float cx = v[0] < nminx ? nminx : v[0] > nmaxx ? nmaxx : v[0];
            float cy = v[1] < nminy ? nminy : v[1] > nmaxy ? nmaxy : v[1];
            if (cx != v[0]) plain_write_f32(f + off, cx);
            if (cy != v[1]) plain_write_f32(f + off + 4, cy);
        }
        LOGI("design-zoom: setScrollLimit map=%d %dx%d visRows=%d limits x[%.1f..%.1f] y[%.1f..%.1f] -> "
             "x[%.1f..%.1f] y[%.1f..%.1f] (dx=%.2f ylo=%.2f yhi=%.2f)",
             mapid, mapw, maph, visrows, (double) minx, (double) maxx, (double) miny, (double) maxy,
             (double) nminx, (double) nmaxx, (double) nminy, (double) nmaxy,
             (double) dxu, (double) ylo, (double) yhi);
    } else {
        LOGI("design-zoom: setScrollLimit map=%d %dx%d visRows=%d limits x[%.1f..%.1f] y[%.1f..%.1f] (mode %s, untouched)",
             mapid, mapw, maph, visrows, (double) minx, (double) maxx, (double) miny, (double) maxy,
             dz_mode_name(g_designzoom_mode));
    }
}

// WorldImpl::drawMsg() @0x63dcbc (JUMP_SLOT 0xbce0f0): shows the location
// label (WorldMap+0x26980) at y = visibleH - 141 (234 for one id), i.e. a
// fixed distance from the top; under the taller canvas that reads too high
// and the 14pt label too small. After the real call, place it at the same
// RELATIVE height it has on the stock canvas (y = H - (H - y) * H/baseH)
// and scale it by H/baseH.
typedef void (*dz_drawmsg_fn)(void *);
static dz_drawmsg_fn p_dz_drawmsg;
DZ_HOOK_STATE(drawmsg)
#define WIMPL_WORLDMAP_OFF 0x1e78
#define WM_MSGLABEL_OFF    0x26980
static void hooked_WorldImpl_drawMsg(void *impl) {
    if (p_dz_drawmsg) p_dz_drawmsg(impl);
    if (g_designzoom_mode != DZ_WORLD) return;
    void *wm = NULL, *label = NULL;
    if (!safe_read((uint8_t *) impl + WIMPL_WORLDMAP_OFF, &wm, 8) || !plausible_ptr(wm)) return;
    if (!safe_read((uint8_t *) wm + WM_MSGLABEL_OFF, &label, 8) || !plausible_ptr(label)) return;
    if (!vtable_in_libchrono(label)) return;
    float w, h, pos[2];
    designzoom_live_size(&w, &h);
    if (h <= g_designzoom_base_h || !safe_read((uint8_t *) label + NODE_POSITION, pos, 8)) return;
    float k = h / g_designzoom_base_h;
    float ny = h - (h - pos[1]) * k;
    dz_node_set_position(label, pos[0], ny);
    void **vt;
    if (safe_read(label, &vt, 8) && plausible_ptr(vt)) {
        void (*setScale)(void *, float);
        if (safe_read(vt + (0x80 / 8), &setScale, 8) && setScale) setScale(label, k);
    }
    LOGI("design-zoom: world label %p y %.1f -> %.1f, scale %.3f", label, (double) pos[1],
         (double) ny, (double) k);
}

// Installs every GOT hook above. Called from nativeSetDesignZoom (part 1)
// when either zoom differs from 1.0. Each hook is independent; a failure
// leaves that one slot untouched and is logged.
static int designzoom_hooks_install(void) {
    int ok = 1;
    ok &= dz_install_got_hook("_ZN12SceneManager6createEii", (void *) hooked_SceneManager_create,
                              (void **) &p_dz_scenemanager_create, &g_dz_smcreate_slot,
                              &g_dz_smcreate_orig, &g_dz_smcreate_saved);
    ok &= dz_install_got_hook("_ZN10FieldScene11createSceneEv", (void *) hooked_FieldScene_createScene,
                              (void **) &p_dz_fieldscene_create, &g_dz_fieldcreate_slot,
                              &g_dz_fieldcreate_orig, &g_dz_fieldcreate_saved);
    ok &= dz_install_got_hook("_ZN10WorldScene11createSceneEv", (void *) hooked_WorldScene_createScene,
                              (void **) &p_dz_worldscene_create, &g_dz_worldcreate_slot,
                              &g_dz_worldcreate_orig, &g_dz_worldcreate_saved);
    ok &= dz_install_got_hook("_ZN7cocos2d8Director12setNextSceneEv", (void *) hooked_Director_setNextScene,
                              (void **) &p_dz_setnextscene, &g_dz_nextscene_slot,
                              &g_dz_nextscene_orig, &g_dz_nextscene_saved);
    ok &= dz_install_got_hook("_ZN8FieldMap14setScrollLimitERK7MapInfo", (void *) hooked_FieldMap_setScrollLimit,
                              (void **) &p_dz_setscrolllimit, &g_dz_scrolllimit_slot,
                              &g_dz_scrolllimit_orig, &g_dz_scrolllimit_saved);
    ok &= dz_install_got_hook("_ZN9WorldImpl7drawMsgEv", (void *) hooked_WorldImpl_drawMsg,
                              (void **) &p_dz_drawmsg, &g_dz_drawmsg_slot,
                              &g_dz_drawmsg_orig, &g_dz_drawmsg_saved);
    dz_resolve_layout_globals();
    return ok;
}

// Per-frame classification (GL thread, from nativeEnforceUiTick): keeps the
// canvas matched to the running scene when a transition slipped past the
// hooks. Logs the running scene class on change only.
static int  g_designzoom_last_logged_scene_valid;
static char g_designzoom_last_logged_scene[96];

static void designzoom_track_scene(void *scene) {
    if (!designzoom_enabled() || !g_designzoom_base_captured) return;
    char tb[96];
    const char *tn = scene ? type_name(scene, tb, sizeof(tb)) : NULL;
    const char *label = tn ? tn : "(none)";
    if (!g_designzoom_last_logged_scene_valid
            || strncmp(g_designzoom_last_logged_scene, label, sizeof(g_designzoom_last_logged_scene)) != 0) {
        LOGI("design-zoom: running scene class=%s", label);
        strncpy(g_designzoom_last_logged_scene, label, sizeof(g_designzoom_last_logged_scene) - 1);
        g_designzoom_last_logged_scene[sizeof(g_designzoom_last_logged_scene) - 1] = 0;
        g_designzoom_last_logged_scene_valid = 1;
    }
    if (g_dz_factory_pending > 0) {
        g_dz_factory_pending--;
        return;
    }
    // Diagnostic: the overworld haze ("weather" node under WorldMap, tiles
    // repositioned every frame by WorldMap::update) -- dump its geometry a
    // few times so its vertical band can be read off logcat.
    static int weather_dumps, weather_tick;
    if (g_designzoom_mode == DZ_WORLD && weather_dumps < 6 && ++weather_tick % 180 == 0) {
        void *wm = wm_resolve(scene);
        void *wn = wm ? dz_find_child_named(wm, "weather") : NULL;
        if (wn) {
            weather_dumps++;
            float pos[2], sc[2], cs[2];
            safe_read((uint8_t *) wn + NODE_POSITION, pos, 8);
            safe_read((uint8_t *) wn + NODE_SCALEX, sc, 8);
            safe_read((uint8_t *) wn + NODE_CONTENT, cs, 8);
            LOGI("design-zoom: weather node %p pos=(%.1f,%.1f) scale=(%.3f,%.3f) size=(%.0f,%.0f)",
                 wn, (double) pos[0], (double) pos[1], (double) sc[0], (double) sc[1],
                 (double) cs[0], (double) cs[1]);
            void *vecp = p_node_getChildren ? p_node_getChildren(wn) : NULL;
            void *ptrs[2];
            if (vecp && safe_read(vecp, ptrs, 16)) {
                void **b = (void **) ptrs[0], **e = (void **) ptrs[1];
                int n = 0;
                float miny = 1e9f, maxy = -1e9f, minx = 1e9f, maxx = -1e9f;
                for (void **c = b; c < e && n < 2048; c++, n++) {
                    void *ch; float cp[2];
                    if (!safe_read(c, &ch, 8) || !plausible_ptr(ch)) continue;
                    if (!safe_read((uint8_t *) ch + NODE_POSITION, cp, 8)) continue;
                    if (cp[1] < miny) miny = cp[1];
                    if (cp[1] > maxy) maxy = cp[1];
                    if (cp[0] < minx) minx = cp[0];
                    if (cp[0] > maxx) maxx = cp[0];
                }
                LOGI("design-zoom:   weather tiles n=%d x[%.1f..%.1f] y[%.1f..%.1f]", n,
                     (double) minx, (double) maxx, (double) miny, (double) maxy);
            }
        }
    }
    if (!scene) return;
    int mode = designzoom_classify_scene(scene);
    if (mode != g_designzoom_mode) {
        LOGI("design-zoom: tick: scene %p (%s) wants %s, canvas is %s -- switching", scene, label,
             dz_mode_name(mode), dz_mode_name(g_designzoom_mode));
        g_designzoom_scene_ptr = scene;
        designzoom_set_mode(mode, "tick");
    }
}

// Exact 1920x1080 game-view screen position of a node's centre. cocos'
// own Node::convertToWorldSpace @0x88c4e8 returns its Vec2 through the
// hidden x8 (sret) register and its Mat4 temporaries the same way, so it
// cannot be called from C (it SIGSEGVed at +112 the first time a battle
// started). Instead walk the parent chain the way Node::getNodeToParent
// Transform does for the untransformed case this game uses (no rotation/
// skew on the UI chain): parent-space point = position + scale * (local -
// anchorInPoints), with the anchor ignored when _ignoreAnchorPointForPosition
// is set (Layers/Scenes/Menus). Offsets from the setters' disassembly:
// _scaleX 0x44, _scaleY 0x48, _position 0x50, _anchorPoint 0x78,
// _contentSize 0x80, _parent 0x190, _ignoreAnchorPointForPosition 0x1fa.
// The design point is then mapped like NO_BORDER does: one uniform scale =
// max(1920/W, 1080/H), design rect centred on the view. Only used while the
// zoom is active; returns 0 (caller falls back to the legacy walk) otherwise
// or when the node is not a live libchrono object.
static int designzoom_screen_px(void *node, float *px, float *py) {
    if (!designzoom_enabled() || !g_designzoom_thiz) return 0;
    if (!plausible_ptr(node) || !vtable_in_libchrono(node)) return 0;
    float cs0[2];
    if (!safe_read((uint8_t *) node + NODE_CONTENT, cs0, 8)) return 0;
    float pt[2] = { cs0[0] * 0.5f, cs0[1] * 0.5f };
    void *n = node;
    for (int i = 0; i < 16 && n; i++) {
        float pos[2], anc[2], csz[2], sc[2];
        uint8_t ignore = 0;
        void *parent;
        if (!plausible_ptr(n) || !vtable_in_libchrono(n)) return 0;
        if (!safe_read((uint8_t *) n + NODE_POSITION, pos, 8)) return 0;
        if (!safe_read((uint8_t *) n + NODE_ANCHOR, anc, 8)) return 0;
        if (!safe_read((uint8_t *) n + NODE_CONTENT, csz, 8)) return 0;
        if (!safe_read((uint8_t *) n + NODE_SCALEX, sc, 8)) return 0;
        if (!safe_read((uint8_t *) n + NODE_IGNOREANCHOR, &ignore, 1)) return 0;
        if (!safe_read((uint8_t *) n + NODE_PARENT, &parent, 8)) return 0;
        float ax = ignore ? 0.0f : anc[0] * csz[0];
        float ay = ignore ? 0.0f : anc[1] * csz[1];
        pt[0] = pos[0] + sc[0] * (pt[0] - ax);
        pt[1] = pos[1] + sc[1] * (pt[1] - ay);
        n = parent;
    }
    float w, h;
    designzoom_live_size(&w, &h);
    if (w <= 0.0f || h <= 0.0f) return 0;
    float sx = 1920.0f / w, sy = 1080.0f / h;
    float s = sx > sy ? sx : sy;
    float offx = (w * s - 1920.0f) * 0.5f;
    float offy = (h * s - 1080.0f) * 0.5f;
    *px = pt[0] * s - offx;
    *py = 1080.0f - (pt[1] * s - offy);
    return 1;
}
// Gate for the FieldMenu/WorldMenu park sweep. On (default) whenever the
// companion second screen replaces the game's own touch buttons; Java turns
// it off in single-display mode (GameState.setCompanionUi) so the stock
// menu buttons stay usable. Plain flag write, any thread.
static int g_park_menus = 1;

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetParkMenus(JNIEnv *env, jclass cls,
                                                              jboolean park) {
    int p = park ? 1 : 0;
    if (p != g_park_menus) LOGI("park menus -> %d", p);
    g_park_menus = p;
}

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeEnforceUiTick(JNIEnv *env, jclass cls) {
    void *scene = find_running_scene();
    if (scene && g_park_menus) enforce_park_walk(scene, 0, 2);
    enforce_battle_ui_hide();
    // Live overworld map: arms/performs the RenderTexture readback. Cheap on
    // every non-overworld frame (one shallow depth-2 type search that misses).
    world_map_tick(scene);
    designzoom_track_scene(scene);
}

// Dump whole regions to files for offline analysis (adb pull + python).
static void dump_file(const char *path, uint8_t *base, int len) {
    if (!plausible_ptr(base)) return;
    FILE *f = fopen(path, "wb");
    if (!f) { LOGI("dump: cannot open %s", path); return; }
    fwrite(base, 1, len, f);
    fclose(f);
    LOGI("dumped %d bytes to %s", len, path);
}

// Like dump_file, but reads via safe_read in 4KB chunks and zero-fills any
// chunk that faults, instead of direct-memcpy'ing an uncertain-sized region.
static void dump_file_safe(const char *path, uint8_t *base, size_t len) {
    // range-only guard: safe_read tolerates bad memory per-chunk, and real
    // game pointers can be 4-byte aligned (plausible_ptr would reject them)
    if (!plausible_any(base)) { LOGI("dump: bad base %p for %s", (void *)base, path); return; }
    FILE *f = fopen(path, "wb");
    if (!f) { LOGI("dump: cannot open %s", path); return; }
    uint8_t chunk[4096];
    size_t off = 0;
    size_t fail_chunks = 0, total_chunks = 0;
    size_t first_fail_off = (size_t)-1;
    while (off < len) {
        size_t n = (len - off < sizeof(chunk)) ? (len - off) : sizeof(chunk);
        total_chunks++;
        if (!safe_read(base + off, chunk, n)) {
            memset(chunk, 0, n);
            fail_chunks++;
            if (first_fail_off == (size_t)-1) first_fail_off = off;
        }
        fwrite(chunk, 1, n, f);
        off += n;
    }
    fclose(f);
    if (fail_chunks) {
        LOGI("dumped %zu bytes (safe) to %s: %zu/%zu chunks failed, first fail @0x%zx",
             len, path, fail_chunks, total_chunks, first_fail_off);
    } else {
        LOGI("dumped %zu bytes (safe) to %s: all %zu chunks ok", len, path, total_chunks);
    }
}

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeDumpToFiles(JNIEnv *env, jclass cls, jstring jdir) {
    const char *dir = (*env)->GetStringUTFChars(env, jdir, NULL);
    char path[512];
    uint8_t *sfc = sfc_work();
    if (sfc) {
        snprintf(path, sizeof(path), "%s/sfcwork.bin", dir);
        dump_file(path, sfc, 0x10000);
    }
    if (g_asm_mem_slot && plausible_ptr(*g_asm_mem_slot)) {
        snprintf(path, sizeof(path), "%s/asmmem.bin", dir);
        dump_file(path, *g_asm_mem_slot, 0x30000);
    }
    // asmmem2.bin: Asm buffer bytes 0x30000..0x80000 -- cSfcWork::GetBattleRam(int)
    // maps battle indexes in here, just past where asmmem.bin stops. Size beyond
    // the real buffer is uncertain, so read safely in 4KB chunks.
    if (g_asm_mem_slot && plausible_ptr(*g_asm_mem_slot)) {
        uint8_t *mem = *g_asm_mem_slot;
        LOGI("asmmem2 src: asm_base=%p asm_base+0x30000=%p", (void *)mem, (void *)(mem + 0x30000));
        snprintf(path, sizeof(path), "%s/asmmem2.bin", dir);
        dump_file_safe(path, mem + 0x30000, 0x50000);
    }
    // btldata.bin: cSfcWork::GetSendBtlDataa() = *(cSfcWork + 0xc0f0), a heap
    // pointer to the live battle data block.
    if (sfc) {
        uint8_t *btl_ptr = NULL;
        int got = safe_read(sfc + GETSENDBTLDATA_OFFSET, &btl_ptr, sizeof(btl_ptr));
        LOGI("btldata src: sfc+0xc0f0=%p -> ptr=%p (read_ok=%d plausible=%d)",
             (void *)(sfc + GETSENDBTLDATA_OFFSET), (void *)btl_ptr, got,
             got ? plausible_ptr(btl_ptr) : 0);
        // the live pointer is only 4-byte aligned (observed 0x...17fc), so
        // plausible_ptr's 8-byte alignment test wrongly rejects it — check
        // range with 4-byte alignment here instead.
        uintptr_t v = (uintptr_t)btl_ptr & 0x00ffffffffffffffull;
        if (got && v > 0x1000000ull && v < (1ull << 48) && (v & 3) == 0) {
            snprintf(path, sizeof(path), "%s/btldata.bin", dir);
            dump_file_safe(path, btl_ptr, 0x8000);
        } else {
            LOGI("btldata: skipped, implausible pointer");
        }
    }
    (*env)->ReleaseStringUTFChars(env, jdir, dir);
}

// Dump the live battle work buffers, using the SceneBattle node cached by
// nativeUpdateBattleFlag. Plain safe_read on cached pointers -- does NOT
// need the GL thread (only touching the scene graph itself does).
#define BTLWORK_OFFSET  0x8
#define BTLCHARA_OFFSET 0x68

JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeDumpBattleBuffers(JNIEnv *env, jclass cls,
                                                                   jstring jdir) {
    if (!g_battle_node) { LOGI("dumpBattleBuffers: no battle node cached"); return; }
    const char *dir = (*env)->GetStringUTFChars(env, jdir, NULL);
    char path[512];

    // Battle (the cocos node) is a facade; the engine object is SceneBattle at
    // Battle+0x320 (Battle::update/isActive/setField all delegate through it).
    // SceneBattle+0x8 = work buffer (getwork8/16), +0x68 = chara buffer
    // (getNChara16); the object itself extends past +0x31D1 (isActive flag).
    uint8_t *sb = NULL;
    int got_sb = safe_read((uint8_t *)g_battle_node + 0x320, &sb, sizeof(sb));
    if (!got_sb || !plausible_any(sb)) {
        LOGI("battle buffers: SceneBattle ptr bad (ok=%d %p)", got_sb, (void *)sb);
        (*env)->ReleaseStringUTFChars(env, jdir, dir);
        return;
    }
    uint8_t *work_ptr = NULL, *chara_ptr = NULL;
    int got_work = safe_read(sb + BTLWORK_OFFSET, &work_ptr, sizeof(work_ptr));
    int got_chara = safe_read(sb + BTLCHARA_OFFSET, &chara_ptr, sizeof(chara_ptr));
    LOGI("battle buffers: node=%p scenebattle=%p work=%p(ok=%d p=%d) chara=%p(ok=%d p=%d)",
         g_battle_node, (void *)sb,
         (void *)work_ptr, got_work, got_work && plausible_any(work_ptr),
         (void *)chara_ptr, got_chara, got_chara && plausible_any(chara_ptr));

    snprintf(path, sizeof(path), "%s/btlobj.bin", dir);
    dump_file_safe(path, sb, 0x4000);
    if (got_work && plausible_any(work_ptr)) {
        snprintf(path, sizeof(path), "%s/btlwork.bin", dir);
        dump_file_safe(path, work_ptr, 0x10000);
    }
    if (got_chara && plausible_any(chara_ptr)) {
        snprintf(path, sizeof(path), "%s/btlchara.bin", dir);
        dump_file_safe(path, chara_ptr, 0x8000);
    }

    (*env)->ReleaseStringUTFChars(env, jdir, dir);
}

// Live battle actor array snapshot for the second-screen panel poller. Same
// pointer chase as nativeDumpBattleBuffers (g_battle_node -> +0x320 SceneBattle
// -> +0x68 chara array), but returns the raw bytes directly instead of writing
// files, and is meant to be called every UI poll tick (~500ms) -- NOT the GL
// thread. Actor array layout (SNES-heritage, verified live): stride 0x80 per
// actor, at least 10 slots; +0x03 = current HP, +0x05 = max HP (u16 LE).
// Slots 0-2 are the party (in party order), slots 3+ are enemies (a slot is
// "present" if max HP > 0). Returns NULL whenever any link in the chain is
// missing/implausible or no battle is active -- callers must treat that as
// "not in battle" and fall back to field mode.
#define BTLCHARA_STRIDE 0x80
#define BTLCHARA_SLOTS  10

JNIEXPORT jbyteArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeReadBattleActors(JNIEnv *env, jclass cls) {
    if (!g_battle_node) return NULL;

    uint8_t *sb = NULL;
    if (!safe_read((uint8_t *)g_battle_node + 0x320, &sb, sizeof(sb)) || !plausible_any(sb)) {
        return NULL;
    }
    uint8_t *chara_ptr = NULL;
    if (!safe_read(sb + BTLCHARA_OFFSET, &chara_ptr, sizeof(chara_ptr)) || !plausible_any(chara_ptr)) {
        return NULL;
    }

    size_t len = BTLCHARA_SLOTS * BTLCHARA_STRIDE;
    uint8_t buf[BTLCHARA_SLOTS * BTLCHARA_STRIDE];
    if (!safe_read(chara_ptr, buf, len)) return NULL;

    jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
    if (!arr) return NULL;
    (*env)->SetByteArrayRegion(env, arr, 0, (jsize)len, (const jbyte *)buf);
    return arr;
}

// ---------------------------------------------------------------------------
// Battle target-selection state (RE record 2026-09-16, from SceneBattle::
// KEY_TASK @0x679950 / CURSOR_TASK @0x679c0c / TARGET @0x67aa00 /
// target000_00 @0x67c100 / key_task_30 @0x679f5c). All offsets are into the
// battle work block B = *(SceneBattle+0x68) -- the same allocation whose
// first 10*0x80 bytes are the actor array nativeReadBattleActors reads.
//   B+0x434c i32  target-selection phase counter: != 0 while the hand
//                 cursor is up and dpad cycles targets (KEY_TASK dispatches
//                 to the target keys on exactly this test, gated on the
//                 acting-actor byte below).
//   B+0x42d8 i32  acting actor (0-2); byte bit7 set = nobody acting.
//   B+0x4358 i32  bit7 = all/area target mode (every candidate selected,
//                 dpad ignored). TARGET() clears it each tick, handlers set it.
//   B+0x436c i32  cursor: index into the candidate list. The ONLY persistent
//                 cursor state; dpad handlers step it, TARGET() re-resolves
//                 the selection from it every tick.
//   B+0x45a0 i32[12] candidate list (actor slots 0-10, 0xff = empty),
//                 rebuilt each tick; acting actor forced to entry 0 when
//                 eligible.
//   B+0x5134 i32[12] resolved selection (actor slots, 0xff-terminated):
//                 [0] = the highlighted target, all of them in area mode.
//                 Copied into the actor's command packet on confirm.
// Party = slots 0-2 (in party order), enemies = slots 3-10.
// ---------------------------------------------------------------------------
#define BTLTGT_PHASE      0x434c
#define BTLTGT_ACTOR      0x42d8
#define BTLTGT_MODE       0x4358
#define BTLTGT_CURSOR     0x436c
#define BTLTGT_CANDIDATES 0x45a0
#define BTLTGT_SELECTED   0x5134
#define BTLTGT_LIST_LEN   12
#define BTLTGT_EMPTY      0xff

// Resolves B (the battle work block) from the cached battle node. Plain
// safe_read on cached pointers, so any thread (like nativeReadBattleActors).
static uint8_t *battle_work_block(void) {
    if (!g_battle_node) return NULL;
    uint8_t *sb = NULL;
    if (!safe_read((uint8_t *)g_battle_node + 0x320, &sb, sizeof(sb)) || !plausible_any(sb)) return NULL;
    uint8_t *b = NULL;
    if (!safe_read(sb + BTLCHARA_OFFSET, &b, sizeof(b)) || !plausible_any(b)) return NULL;
    return b;
}

// [active, allMode, count, slot0, slot1, ...] -- the resolved selection as
// actor slots; count 0 (and active 0) when not selecting. NULL when not in
// battle / unreadable. Any thread.
JNIEXPORT jintArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeReadBattleTargeting(JNIEnv *env, jclass cls) {
    uint8_t *b = battle_work_block();
    if (!b) return NULL;
    int32_t phase = 0, actor = 0, mode = 0, sel[BTLTGT_LIST_LEN];
    if (!safe_read(b + BTLTGT_PHASE, &phase, 4) || !safe_read(b + BTLTGT_ACTOR, &actor, 4)
            || !safe_read(b + BTLTGT_MODE, &mode, 4)
            || !safe_read(b + BTLTGT_SELECTED, sel, sizeof(sel))) {
        return NULL;
    }
    int active = phase != 0 && !(actor & 0x80);
    jint out[3 + BTLTGT_LIST_LEN];
    int n = 0;
    if (active) {
        for (int i = 0; i < BTLTGT_LIST_LEN; i++) {
            if (sel[i] == BTLTGT_EMPTY || sel[i] < 0 || sel[i] > 10) break;
            out[3 + n++] = sel[i];
        }
    }
    out[0] = active;
    out[1] = (mode & 0x80) ? 1 : 0;
    out[2] = n;
    jintArray arr = (*env)->NewIntArray(env, 3 + n);
    if (!arr) return NULL;
    (*env)->SetIntArrayRegion(env, arr, 0, 3 + n, out);
    return arr;
}

// Moves the target cursor to actor slot `slot` by pointing B+0x436c at the
// candidate-list entry holding it; TARGET() re-resolves the selection and
// cur_task_30 moves the hand on the next battle tick, and confirm then
// reads that selection -- so this is honored exactly like dpad presses
// would be. Refused (0) outside target selection, in all/area mode (no
// cursor to move), or when `slot` isn't a current candidate. GL thread
// (the game's tick reads the cursor there).
JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetBattleTargetSlot(JNIEnv *env, jclass cls,
                                                                     jint slot) {
    uint8_t *b = battle_work_block();
    if (!b) return JNI_FALSE;
    int32_t phase = 0, actor = 0, mode = 0, cand[BTLTGT_LIST_LEN];
    if (!safe_read(b + BTLTGT_PHASE, &phase, 4) || !safe_read(b + BTLTGT_ACTOR, &actor, 4)
            || !safe_read(b + BTLTGT_MODE, &mode, 4)
            || !safe_read(b + BTLTGT_CANDIDATES, cand, sizeof(cand))) {
        return JNI_FALSE;
    }
    if (phase == 0 || (actor & 0x80) || (mode & 0x80)) return JNI_FALSE;
    for (int i = 0; i < BTLTGT_LIST_LEN; i++) {
        if (cand[i] == BTLTGT_EMPTY) break;
        if (cand[i] == slot) {
            int32_t idx = i;
            memcpy(b + BTLTGT_CURSOR, &idx, 4);
            LOGI("battle-target: cursor -> candidate %d (slot %d)", i, slot);
            return JNI_TRUE;
        }
    }
    return JNI_FALSE;
}

// ---------------------------------------------------------------------------
// Battle results accumulator (EXP/Gold/TP/item drops), read from the native
// "battlework" struct at *(SceneBattle+0x60) -- a separate allocation from
// both the SNES-emulated Asm memory (*(sb+0x8)) and the actor array
// (sb+0x68, see nativeReadBattleActors). See scratchpad/battle_results_report.md
// for the disassembly this is derived from (SceneBattle::exp_get/comment_out2).
// Layout, all offsets relative to bw = *(u64*)(sb+0x60):
//   +0x1640 u32 total EXP gained this fight
//   +0x1694 u32 total Gold gained
//   +0x1758 u32 total TP gained
//   +0x16b8 u8  step-enable bitfield (bit meanings per comment_out2's guards)
//   +0x16b0 i32[] item-drop list, walked forward here (up to 8 slots)
// sb+0x22f4 (i32) is comment_out2's own results-phase step index (0=EXP,
// 2=TP, 4=Gold, 8/16/24=items, ... 32=idle) -- see battle_results_phase()
// above, which reads the same field for a different purpose (party/enemy
// scene visibility, not the message content itself).
// ---------------------------------------------------------------------------

// Sanity bounds for the candidate exp/gold/tp values tried below -- plainly
// implausible results screens (garbage memory misread as these fields) blow
// past these, a real fight never will.
static const uint32_t RESULTS_EXP_MAX  = 100000u;
static const uint32_t RESULTS_GOLD_MAX = 1000000u;
static const uint32_t RESULTS_TP_MAX   = 1000u;

// Reads the candidate exp/gold/tp/flags fields at the same fixed relative
// offsets (+0x1640/+0x1694/+0x1758/+0x16b8) off `base`, whatever `base`
// turns out to actually be for a given candidate. Returns 1 and fills
// *exp/*gold/*tp/*flags only when all three of exp/gold/tp read cleanly and
// fall within the sanity bounds above; 0 otherwise (candidate rejected).
static int results_try_base(uint8_t *base, uint32_t *exp, uint32_t *gold, uint32_t *tp,
                             uint8_t *flags) {
    uint32_t e = 0, g = 0, t = 0;
    if (!safe_read(base + 0x1640, &e, sizeof(e))) return 0;
    if (!safe_read(base + 0x1694, &g, sizeof(g))) return 0;
    if (!safe_read(base + 0x1758, &t, sizeof(t))) return 0;
    if (e > RESULTS_EXP_MAX || g > RESULTS_GOLD_MAX || t > RESULTS_TP_MAX) return 0;
    uint8_t f = 0;
    safe_read(base + 0x16b8, &f, sizeof(f));
    *exp = e; *gold = g; *tp = t; *flags = f;
    return 1;
}

// Returns NULL when there's no active battle node or SceneBattle can't be
// resolved. Otherwise an int array [step, exp, gold, tp, flags, itemCount,
// items...].
//
// The battlework base at *(sb+0x60) fails plausible_ptr in practice (see
// battle_results_report.md), so this tries three candidate interpretations
// of "where the accumulator struct actually is", in order, and uses the
// first one whose exp/gold/tp come out sane:
//   A: the raw u64 at sb+0x60, treated as a pointer, if it passes
//      plausible_ptr (the original assumption).
//   B: an embedded struct living directly at sb+0x60 itself (no extra
//      indirection) -- i.e. exp read from sb+0x60+0x1640, etc.
//   C: the pointer at sb+0x8, the SNES-emulated Asm memory base already
//      used elsewhere (see nativeReadBattleActors's comment) -- the
//      accumulator might live in that emulated RAM at the same relative
//      offsets.
// If none is sane, returns [step, -1, -1, -1, 0, 0] (flags 0, itemCount 0)
// with step still populated, so callers can distinguish "not in results
// yet" from "results active but accumulator unreadable". Safe to call from
// any thread -- plain safe_read chase off the cached g_battle_node pointer,
// like nativeReadBattleActors/battle_results_phase.
JNIEXPORT jintArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetBattleResults(JNIEnv *env, jclass cls) {
    // Layout (RE record 2026-09-16, SceneBattle::comment_out2 @0x69d47c --
    // see the block comment above and NOTES.md "Battle results step
    // machine"): comment_out2 is a 33-entry jump table on sb+0x22f4. Even
    // steps are one-tick setup handlers, odd steps a shared wait handler;
    // steps 0-7 party-wide rewards, then three 8-step per-character blocks
    // (8-15 slot 0, 16-23 slot 1, 24-31 slot 2), 32 = done. Companion state:
    // sb+0x22f8 = character slot cursor, sb+0x22fc = sub-counter (items /
    // techs / level-ups left), sb+0x2300 = window timer.
    //   1  EXP window (msg 37)          3  TP window (msg 38)
    //   7  Gold window (msg 39) when sub == 6, else an ITEM window (msg 40)
    //      showing drop slot (5 - sub): setup step 6 scans the six i32 drop
    //      slots at bw+0x1698..0x16ac (NOT 0x16b0, which is only the scan
    //      base), sets the window, then decrements sub -- so step 7 with
    //      sub == s is slot 5-s. Gold jumps 4 -> 7 with sub = 6.
    //   9/17/25 level-up (msg 41), character = bw[0x5a0 + idx*4]
    //   11/19/27 tech learned (msg 42), id = bw[0x1abc + (idx*8 + 7 - sub)*4]
    //   13/21/29 dual tech learned (msg 43), id = bw[0x17cc + (bw[0x17f4]-1)*4]
    //   15/23/31 triple tech learned (msg 44), id = bw[0x17f8]
    // Even steps carry no message and pass in one tick each (a poll can
    // land on 18/22/... between blocks). Drop id encoding: category =
    // id >> 12, index = id & 0xfff, name line = TopIndex[category] + index
    // (see ChronoAssets.getDropItemName).
    // Returned int[]: [step, exp, gold, tp, flags, sub, idx, charId, techId,
    //                  dualId, tripleId, 6, slot0..slot5]
    if (!g_battle_node) return NULL;

    uint8_t *sb = NULL;
    if (!safe_read((uint8_t *)g_battle_node + 0x320, &sb, sizeof(sb)) || !plausible_any(sb)) {
        return NULL;
    }

    int32_t step = 0, sub = 0, idx = 0;
    if (!safe_read(sb + 0x22f4, &step, sizeof(step))) return NULL;
    safe_read(sb + 0x22f8, &idx, sizeof(idx));
    safe_read(sb + 0x22fc, &sub, sizeof(sub));

    // Logged on every (step, sub) change: the gold -> item transition is
    // 7 -> 6 -> 7 with only sub differing, which a step-only log misses.
    static int32_t g_last_logged_results_step = INT32_MIN;
    static int32_t g_last_logged_results_sub = INT32_MIN;
    int step_changed = (step != g_last_logged_results_step || sub != g_last_logged_results_sub);
    g_last_logged_results_sub = sub;

    uint64_t raw_bw = 0;
    safe_read(sb + 0x60, &raw_bw, sizeof(raw_bw));

    uint64_t asm_ptr = 0;
    safe_read(sb + 0x8, &asm_ptr, sizeof(asm_ptr));

    uint8_t *candidates[3] = {NULL, NULL, NULL};
    if (plausible_any((void *)raw_bw)) candidates[0] = (uint8_t *)raw_bw;
    candidates[1] = sb + 0x60;
    if (plausible_ptr((void *)asm_ptr)) candidates[2] = (uint8_t *)asm_ptr;

    static const char kLabels[3] = {'A', 'B', 'C'};
    uint32_t exp = 0, gold = 0, tp = 0;
    uint8_t flags = 0;
    uint8_t *bwp = NULL;
    char used = 0;

    for (int i = 0; i < 3; i++) {
        if (!candidates[i]) continue;
        if (results_try_base(candidates[i], &exp, &gold, &tp, &flags)) {
            bwp = candidates[i];
            used = kLabels[i];
            break;
        }
    }

    enum { RES_N = 12 + 6 };
    jint buf[RES_N];
    memset(buf, 0, sizeof(buf));
    buf[0] = step;
    buf[5] = sub;
    buf[6] = idx;
    buf[7] = buf[8] = buf[9] = buf[10] = -1;
    buf[11] = 6;
    if (!bwp) {
        buf[1] = buf[2] = buf[3] = -1;
        if (step_changed) {
            LOGI("battle-results: step=%d (no candidate base sane)", step);
            g_last_logged_results_step = step;
        }
    } else {
        buf[1] = (jint) exp;
        buf[2] = (jint) gold;
        buf[3] = (jint) tp;
        buf[4] = flags;
        int32_t items[6] = {0};
        safe_read(bwp + 0x1698, items, sizeof(items));
        for (int i = 0; i < 6; i++) buf[12 + i] = (items[i] > 0 && items[i] <= 0xFFFF) ? items[i] : 0;
        if (idx >= 0 && idx < 3) {
            int32_t v = -1;
            if (safe_read(bwp + 0x5a0 + (size_t)idx * 4, &v, 4)) buf[7] = v;
            int tpos = idx * 8 + 7 - sub;
            if (tpos >= 0 && tpos < 24 && safe_read(bwp + 0x1abc + (size_t)tpos * 4, &v, 4)) buf[8] = v;
        }
        int32_t dcur = 0;
        if (safe_read(bwp + 0x17f4, &dcur, 4) && dcur >= 1 && dcur <= 10) {
            int32_t v = -1;
            if (safe_read(bwp + 0x17cc + (size_t)(dcur - 1) * 4, &v, 4)) buf[9] = v;
        }
        int32_t tri = -1;
        if (safe_read(bwp + 0x17f8, &tri, 4)) buf[10] = tri;
        if (step_changed) {
            LOGI("battle-results: step=%d sub=%d idx=%d base=%c exp=%u gold=%u tp=%u flags=0x%02x "
                 "drops=[%d %d %d %d %d %d] chr=%d tech=%d dual=%d tri=%d",
                 step, sub, idx, used, exp, gold, tp, flags,
                 buf[12], buf[13], buf[14], buf[15], buf[16], buf[17],
                 buf[7], buf[8], buf[9], buf[10]);
            g_last_logged_results_step = step;
        }
    }

    jintArray arr = (*env)->NewIntArray(env, RES_N);
    if (!arr) return NULL;
    (*env)->SetIntArrayRegion(env, arr, 0, RES_N, buf);
    return arr;
}

// Raw bytes of the embedded cSfcWork object itself (for calibration dumps).
JNIEXPORT jbyteArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeReadSfc(JNIEnv *env, jclass cls, jint off, jint len) {
    if (len <= 0 || len > 0x10000 || off < 0) return NULL;
    uint8_t *sfc = sfc_work();
    if (!sfc) return NULL;
    jbyteArray arr = (*env)->NewByteArray(env, len);
    if (!arr) return NULL;
    (*env)->SetByteArrayRegion(env, arr, 0, len, (const jbyte *)(sfc + off));
    return arr;
}


// ---------------------------------------------------------------------------
// Live overworld map: the game's own map DATA (not its textures).
//
// FIRST ATTEMPT, ABANDONED -- recorded here so it is not retried. WorldMap
// holds twelve cocos2d::RenderTextures (six terrain at +0x26868, six front
// chips at +0x268c8) and `WorldMap::Init2` fills them at map load. Reading
// them back through their own FBOs works perfectly (6/6 cells, ~20ms, no GL
// error) but the CONTENT is wrong for our purpose: during gameplay those RTs
// hold a 2x-magnified scrolling window around the party, tiled across the six
// cells -- not the whole 1x world. The full-world 1536x1024 fill only happens
// on `enterMiniMap`, i.e. only while the player is actually looking at the
// game's map screen. See git history for the readback implementation.
//
// WHAT WE DO INSTEAD. The overworld is 96x64 metatiles in TWO u8 layers, and
// WorldMap keeps them live and patched (bridges built, craters opened) at a
// fixed offset. That is only 12KB, it is always current, and it is exactly the
// on-disk `Map_%04d.dat` layout -- so we snapshot those bytes and re-run the
// SAME `WorldMapCompositor` the first-launch offline renderer uses. The result
// is a full 3072x2048 render that reflects live story state, with no GL work
// at all.
//
// Offsets verified against llvm-objdump of libchrono.so v2.1.5 (arm64):
//   WorldScene+0x320    WorldImpl*    (WorldScene::mapButton @0x60bc64:
//                                      ldr x8,[x0,#0x320]; ldr x8,[x8])
//   WorldImpl+0x00      Asm memory base                (same instruction pair)
//   WorldImpl+0x1e78    WorldMap*     (@0x60b00c: str x1,[x0,#0x1e78])
//   WorldMap+0x320      era / world index 0..6         (markMiniMap @0x60a548)
//   WorldMap+0x237e0    world::MapData, the metatile grid:
//                       WorldMap::GetMapData(l,x,y) @0x609b18 computes
//                         mov w8,#0x1800 ; mov w9,#0x60
//                         smaddl x8, l, 0x1800, this   ; layer stride 0x1800
//                         smaddl x8, y, 0x60, x8       ; row stride 96
//                         mov w9,#0x237e0 ; add x8,x8,x ; ldrb [x8,x9]
//                       i.e. *(u8*)(this + 0x237e0 + l*0x1800 + y*96 + x).
//                       PutMapData @0x609b3c writes through the identical
//                       expression, and world::MapData::GetMapData @0x6066e0
//                       is the same math with no +0x237e0 -- confirming
//                       WorldMap embeds a world::MapData there.
//                       So layer 0 is at +0x237e0 and layer 1 at +0x24fe0,
//                       CONTIGUOUS and 0x1800 apart: the 0x3000-byte copy
//                       matches Map_%04d.dat byte for byte (layer 0 at file
//                       offset 0, layer 1 at 0x1800).
//   WorldMap+0x26d88    u8 map-dirty flag: set by PutMapData @0x609ba4,
//                       consumed at the top of WorldMap::update @0x608518
//                       (ldrb w8,[x28,#0xd88]; cbz -> ReWrite; strb wzr).
//
// The snapshot is taken on the GL thread (the scene graph is unsafe to walk
// off-thread) into a static buffer, so the accessors below never touch the
// scene graph and are callable from any thread -- and, crucially, can never
// read through a WorldMap* that the scene teardown has already freed.
// ---------------------------------------------------------------------------

#define WS_IMPL_OFFSET        0x320
#define WIMPL_WORLDMAP_OFFSET 0x1e78
#define WM_ERA_OFFSET         0x320
#define WM_MAPDATA_OFFSET     0x237e0
#define WM_DIRTY_OFFSET       0x26d88

#define WM_LAYER_BYTES 0x1800              // 96 * 64
#define WM_MAP_BYTES   (2 * WM_LAYER_BYTES) // 0x3000 -- one Map_%04d.dat

// GL-thread snapshot of the live metatile grid, plus an FNV-1a hash of it so
// the Java poller can detect a change with one JNI int call instead of hauling
// 12KB across the boundary twice a second.
static uint8_t  g_wm_map[WM_MAP_BYTES];
static volatile int      g_wm_map_valid;
static volatile uint32_t g_wm_map_hash;
static volatile int g_wm_present;      // WorldScene + WorldMap both resolve
static volatile int g_wm_last_dirty = -1;
static volatile int g_wm_ready_wm_era = -1; // WorldMap+0x320 (diagnostic; NOT the panel's era id)
static int g_wm_snapshots;

static uint32_t wm_fnv1a(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

// WorldScene -> WorldImpl -> WorldMap, every read guarded. Returns NULL for
// every non-overworld scene (field, battle, menus) without touching anything.
static void *wm_resolve(void *scene) {
    if (!scene) return NULL;
    void *ws = find_node_by_type(scene, "WorldScene", 2);
    if (!ws || !vtable_in_libchrono(ws)) return NULL;
    void *impl = NULL;
    if (!safe_read((uint8_t *) ws + WS_IMPL_OFFSET, &impl, 8) || !plausible_ptr(impl)) return NULL;
    void *wm = NULL;
    if (!safe_read((uint8_t *) impl + WIMPL_WORLDMAP_OFFSET, &wm, 8) || !plausible_ptr(wm)) return NULL;
    if (!vtable_in_libchrono(wm)) return NULL;
    return wm;
}

// Per-rendered-frame tick, called from nativeEnforceUiTick with the scene it
// already resolved. On a non-overworld frame this is one shallow depth-2 type
// search that misses immediately; on the overworld it adds a 12KB
// process_vm_readv (single-digit microseconds) and an FNV pass.
static void world_map_tick(void *scene) {
    void *wm = wm_resolve(scene);
    if (!wm) {
        if (g_wm_present) {
            LOGI("worldmap: WorldScene gone");
            g_wm_present = 0;
            g_wm_last_dirty = -1;
            // The snapshot deliberately SURVIVES the scene: the panel keeps
            // showing the last known world after the party goes indoors,
            // which is exactly what the DS-style map wants.
        }
        return;
    }
    if (!g_wm_present) {
        g_wm_present = 1;
        LOGI("worldmap: WorldScene appeared");
    }

    uint8_t dirty = 0;
    if (safe_read((uint8_t *) wm + WM_DIRTY_OFFSET, &dirty, 1)) g_wm_last_dirty = dirty;
    // Snapshot only once the game has finished applying a change. PutMapData
    // sets the dirty byte on every single metatile write, so a scripted map
    // edit (a bridge, a crater) is a burst of writes across frames; sampling
    // mid-burst would hash a half-applied grid and cost one extra recomposite.
    if (dirty) return;

    uint8_t buf[WM_MAP_BYTES];
    if (!safe_read((uint8_t *) wm + WM_MAPDATA_OFFSET, buf, sizeof(buf))) return;
    uint32_t h = wm_fnv1a(buf, sizeof(buf));
    if (g_wm_map_valid && h == g_wm_map_hash) return;

    int era = -1;
    safe_read((uint8_t *) wm + WM_ERA_OFFSET, &era, 4);
    memcpy(g_wm_map, buf, sizeof(buf));
    g_wm_ready_wm_era = era;
    // Release store pairs with the acquire loads in the accessors below:
    // g_wm_map is filled by this (GL) thread and read by the main thread.
    g_wm_map_hash = h;
    __atomic_store_n(&g_wm_map_valid, 1, __ATOMIC_RELEASE);
    g_wm_snapshots++;
    LOGI("worldmap: map data snapshot #%d hash=0x%08x WorldMap+0x320=%d (%d bytes)",
         g_wm_snapshots, h, era, WM_MAP_BYTES);
}

// --- JNI -------------------------------------------------------------------

/** 1 while the running scene contains a WorldScene whose WorldMap resolves. */
JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldScenePresent(JNIEnv *env, jclass cls) {
    return g_wm_present ? JNI_TRUE : JNI_FALSE;
}

/** The game's own map-dirty byte (WorldMap+0x26d88) as last seen by the GL tick; -1 = no WorldScene. */
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldMapDirty(JNIEnv *env, jclass cls) {
    return g_wm_present ? (jint) g_wm_last_dirty : -1;
}

/**
 * FNV-1a hash of the live metatile grid, or 0 when nothing has been snapshotted
 * yet. The cheap change signal: the Java poller compares this and only pulls
 * the 12KB when it moves.
 */
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldMapHash(JNIEnv *env, jclass cls) {
    if (!__atomic_load_n(&g_wm_map_valid, __ATOMIC_ACQUIRE)) return 0;
    return (jint) g_wm_map_hash;
}

/** WorldMap+0x320 (the WorldMap object's own 0..6 world index) for the last snapshot, or -1. Diagnostic: this is NOT the same id space as nativeGetWorldEra(). */
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldMapIndex(JNIEnv *env, jclass cls) {
    return (jint) g_wm_ready_wm_era;
}

/**
 * Copies the live 96x64 x2-layer metatile grid (12288 bytes, exactly the
 * Map_%04d.dat layout: layer 0 at offset 0, layer 1 at 0x1800) into
 * {@code out}. False when no snapshot exists yet (never been on the overworld)
 * or the array is too small. Any thread -- reads the GL thread's static
 * snapshot, never the scene graph.
 */
JNIEXPORT jboolean JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldMapData(JNIEnv *env, jclass cls,
                                                                jbyteArray out) {
    if (!out || !__atomic_load_n(&g_wm_map_valid, __ATOMIC_ACQUIRE)) return JNI_FALSE;
    if ((*env)->GetArrayLength(env, out) < WM_MAP_BYTES) return JNI_FALSE;
    (*env)->SetByteArrayRegion(env, out, 0, WM_MAP_BYTES, (const jbyte *) g_wm_map);
    return JNI_TRUE;
}

/** Size of the buffer {@link #nativeGetWorldMapData} wants (0x3000). */
JNIEXPORT jint JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldMapDataSize(JNIEnv *env, jclass cls) {
    return WM_MAP_BYTES;
}

// Pixel-granular party/Epoch position, straight out of the same Asm memory
// WorldMap::markMiniMap @0x60a4f0 reads (verified instruction by
// instruction):
//   party  Px = u16 @0x2E283            (0x60a52c: mov w8,#0xe283; ldrh)
//          Py = u16 @0x2E285            (0x60a544: mov w8,#0xe285; ldrh)
//   Epoch shown only when  (i8)asmmem[0x2E294] < 0   (0x60a6f4: ldrsb; tbz #31)
//                    and   u16@0x2E100 == u16@0x2E29F (0x60a708/0x60a718)
//          Ex = asmmem[0x2E290] | (asmmem[0x2E291] << 8)  (0x60a734/0x60a738)
//          Ey = u16 @0x2E292                              (0x60a744: mov w9,#0xe292)
//
// CALIBRATED ON DEVICE (2026-09-04): these are already world-image pixels at
// 1x with a top-left origin -- logcat showed partyRaw=(280,280) against
// tile=(35,35) and partyRaw=(280,296) against tile=(37 -> 296/8), i.e.
// raw == tile*8 exactly, on both axes. The (-256, +256) shift derived
// statically from markMiniMap's node-space transform does NOT apply (that
// algebra described the RenderTexture mosaic's own space, which we no longer
// use), and neither does the modulo wrap. So the conversion is the identity,
// and the raw values are returned alongside the derived ones purely so the
// log line stays self-checking.
// Plain safe_read off the global Asm buffer, so callable from any thread.
#define WM_PARTY_X_OFFSET    0x2E283
#define WM_PARTY_Y_OFFSET    0x2E285
#define WM_EPOCH_FLAG_OFFSET 0x2E294
#define WM_EPOCH_ERA_OFFSET  0x2E29F
#define WM_EPOCH_X_OFFSET    0x2E290
#define WM_EPOCH_Y_OFFSET    0x2E292

// Full world in 1x pixels: 96 x 64 metatiles of 16px. The composited render is
// 2x (3072x2048), but the panel maps proportionally, so markers stay in 1x.
#define WM_WORLD_PX_W 1536
#define WM_WORLD_PX_H 1024

/** {partyImgX, partyImgY, epochImgX, epochImgY, epochVisible, rawPx, rawPy,
 *  rawEx, rawEy} in 1x world-image pixels, top-left origin. Party entries are
 *  -1 if unreadable or out of range; Epoch entries are -1 unless epochVisible
 *  is 1. NULL when the Asm buffer isn't attached. */
JNIEXPORT jintArray JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeGetWorldPixelPos(JNIEnv *env, jclass cls) {
    jint buf[9];
    for (int i = 0; i < 9; i++) buf[i] = -1;
    buf[4] = 0;
    if (!g_asm_mem_slot) return NULL;
    uint8_t *mem = *g_asm_mem_slot;
    if (!plausible_ptr(mem)) return NULL;

    uint16_t px = 0, py = 0;
    if (safe_read(mem + WM_PARTY_X_OFFSET, &px, 2) && safe_read(mem + WM_PARTY_Y_OFFSET, &py, 2)) {
        buf[5] = px;
        buf[6] = py;
        if (px < WM_WORLD_PX_W && py < WM_WORLD_PX_H) {
            buf[0] = px;
            buf[1] = py;
        }
    }

    int8_t flag = 0;
    uint16_t era_now = 0, era_epoch = 0;
    if (safe_read(mem + WM_EPOCH_FLAG_OFFSET, &flag, 1) && flag < 0
            && safe_read(mem + WORLD_ERA_RAW_OFFSET, &era_now, 2)
            && safe_read(mem + WM_EPOCH_ERA_OFFSET, &era_epoch, 2)
            && era_now == era_epoch) {
        uint8_t exlo = 0, exhi = 0;
        uint16_t ey = 0;
        if (safe_read(mem + WM_EPOCH_X_OFFSET, &exlo, 1)
                && safe_read(mem + WM_EPOCH_X_OFFSET + 1, &exhi, 1)
                && safe_read(mem + WM_EPOCH_Y_OFFSET, &ey, 2)) {
            int ex = exlo | (exhi << 8);
            buf[7] = ex;
            buf[8] = ey;
            if (ex < WM_WORLD_PX_W && ey < WM_WORLD_PX_H) {
                buf[2] = ex;
                buf[3] = ey;
                buf[4] = 1;
            }
        }
    }

    jintArray arr = (*env)->NewIntArray(env, 9);
    if (!arr) return NULL;
    (*env)->SetIntArrayRegion(env, arr, 0, 9, buf);
    return arr;
}

// ---------------------------------------------------------------------------
// Fast-forward: cocos2d::Scheduler::_timeScale. See NOTES.md "Fast-forward
// research (2026-09-15)" for the disassembly this is based on.
//
//   Director::getInstance()   exported, already dlsym'd as p_dir_getInstance
//   Director+0xa0             cocos2d::Scheduler* (_scheduler)
//   Scheduler+0x24            float _timeScale (default 1.0f)
//
// Every game mode (Battle/FieldMap/WorldImpl/SpecialEventScene) converts
// cocos delta-time into 1..10 SNES logic frames per render using the same
// `acc += dt; n = (int)(acc*60)` idiom, so scaling dt via _timeScale scales
// the whole game uniformly. Scheduler::setTimeScale is inlined in the game
// (no non-library writer of Scheduler+0x24 exists), so writing the float
// directly IS the setter -- there is nothing else to call.
// ---------------------------------------------------------------------------
#define SCHEDULER_OFFSET     0xa0
#define TIMESCALE_OFFSET     0x24

static volatile float g_game_speed = 1.0f;
static int g_timescale_verified;      // 1 once we've confirmed the offset reads 1.0f
static int g_timescale_offset_bad;    // 1 if the first read didn't match 1.0f -- never write
static float g_timescale_last_applied = 1.0f; // for change-only LOGI

// Plain pointer write, not process_vm_writev: the target is game heap that
// we've just successfully safe_read from (so it's mapped and, per the RE
// notes, plain writable -- process_vm_writev is a separate seccomp-gated
// syscall from process_vm_readv and there's no reason to risk it here).
// Address is validated with plausible_ptr by the only caller before this
// runs.
static void plain_write_f32(void *addr, float val) {
    *(float *)addr = val;
}

/**
 * Sets the desired game speed multiplier. Any thread -- just stores a clamped
 * float; the actual Scheduler write happens on the GL thread via
 * nativeApplyGameSpeed (or the periodic re-assert from nativeUpdateBattleFlag).
 */
JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeSetGameSpeed(JNIEnv *env, jclass cls, jfloat speed) {
    if (speed < 0.25f) speed = 0.25f;
    if (speed > 10.0f) speed = 10.0f;
    g_game_speed = speed;
}

/**
 * Applies g_game_speed to cocos2d::Scheduler::_timeScale. GL thread only --
 * call via Cocos2dxHelper.runOnGLThread. On the very first successful read of
 * the Scheduler+0x24 slot, requires it to read exactly 1.0f (the engine's own
 * default and never touched by game code, per NOTES.md) before trusting the
 * offset; if it reads anything else, logs once and never writes (offset would
 * be wrong on this build). Only LOGIs when the value actually changes.
 */
JNIEXPORT void JNICALL
Java_com_kalenjohnson_chronoduo_GameState_nativeApplyGameSpeed(JNIEnv *env, jclass cls) {
    if (g_timescale_offset_bad) return;
    if (!p_dir_getInstance) return;
    uint8_t *dir = (uint8_t *)p_dir_getInstance();
    if (!plausible_ptr(dir)) return;
    uint8_t *sched = NULL;
    if (!safe_read(dir + SCHEDULER_OFFSET, &sched, sizeof(sched)) || !plausible_ptr(sched)) return;

    float cur = 0.0f;
    if (!safe_read(sched + TIMESCALE_OFFSET, &cur, sizeof(cur))) return;

    if (!g_timescale_verified) {
        if (cur != 1.0f) {
            g_timescale_offset_bad = 1;
            LOGE("fast-forward: Scheduler+0x%x read %.4f (expected 1.0) -- offset wrong, disabling",
                 TIMESCALE_OFFSET, cur);
            return;
        }
        g_timescale_verified = 1;
        LOGI("fast-forward: verified Scheduler+0x%x == 1.0 (sched=%p)", TIMESCALE_OFFSET, (void *)sched);
    }

    float target = g_game_speed;
    if (cur != target) {
        plain_write_f32(sched + TIMESCALE_OFFSET, target);
        if (target != g_timescale_last_applied) {
            LOGI("fast-forward: timeScale %.3f -> %.3f", cur, target);
            g_timescale_last_applied = target;
        }
    }
}
