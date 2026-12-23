// pack_ui_test - the UI composition inputs of the i0 pack: the ui / backbuffer roles (R162 / R163), the ui_mode
// patch (cb dword 14 of the blend dispatch) and the rebinding of slots 8 / 9 / 10 of dispatch 31 - the
// libxess-weights tools/pack_ui.py precedent applied to f5low's own generator.
//
// Part 1 - the recipe text (recipe\i0\manifest.tmpl and hdr\manifest.tmpl): the two resources, the two roles,
//   the three binds of the blend dispatch (plain, not the captured two-frame form) and the patch.
// Part 2 - recipe\i0\parts.json: the rc43 mask covers dwords 14 and 16 (the kernel UI mode and the pass index);
//   the hdr\ recipe has no mask of its own (it shares the parent's data/rc43.bin).
// Part 3 - a tiny pack folder (host only, like pack_gridscale_test): roles resolve, HasPatch, SetPatchBits writes
//   the dword, SetPass leaves it, a pack without the patch keeps the silent no-op, roles absent -> Role < 0
//   (the generator then falls back to mode 1), and the two-frame bind form parses as it parsed before.
// Part 5 - src/ui_rules.h: the frames API stays mode 1 without the host opt-in, the HDR10 UI texture format, AUTO on HDR10 (host only).
// Part 4 - the FULL pack built in memory (needs libxess_fg.dll and f5low.dll as arguments; the recipe rides in
// f5low.dll's resource 102, as in f5low.dll itself): the built pack's manifest carries the roles / binds /
// patch in the SDR and the hdr\ part, the blend dispatch's rc43 dwords 14 and 16 are zero (the mask), the
// captured size dwords are intact and SetPatchBits works on the built pack.
//
// Usage: pack_ui_test.exe <repo root> [libxess_fg.dll] [f5low.dll]
//   (Part 4 runs only with both extra arguments; the CI run has neither libxess_fg.dll nor a built DLL.)
// Exit code: 0 = all passed, 1 = usage / unreadable, 2 = a check failed.
#include "../src/pack_build.h"
#include "../src/intel_file_source.h"
#include "../src/recipe_json.h"
#include "../src/xefg_pack.h"
#include "../src/ui_rules.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int g_fail = 0, g_run = 0;

#define CHECK(cond, what)                                                                  \
    do                                                                                     \
    {                                                                                      \
        ++g_run;                                                                           \
        if (!(cond))                                                                       \
        {                                                                                  \
            ++g_fail;                                                                      \
            printf("FAIL  %s  (%s:%d)\n", what, __FILE__, __LINE__);                       \
        }                                                                                  \
    } while (0)

static bool ReadFile(const fs::path& p, std::string& out)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

static std::string Trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

// The lines of one manifest's text, with CR stripped.
static std::vector<std::string> Lines(const std::string& text)
{
    std::vector<std::string> out;
    size_t p = 0;
    for (;;)
    {
        const size_t e = text.find('\n', p);
        std::string l = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
        out.push_back(l);
        if (e == std::string::npos) break;
        p = e + 1;
    }
    return out;
}

static bool HasLine(const std::vector<std::string>& lines, const std::string& what)
{
    for (const std::string& l : lines)
        if (Trim(l) == what)
            return true;
    return false;
}

// The body of one dispatch: every indented line from the "dispatch <n> ..." line up to the next unindented one.
static std::vector<std::string> DispatchBody(const std::vector<std::string>& lines, int n)
{
    std::vector<std::string> out;
    bool in = false;
    for (const std::string& raw : lines)
    {
        const std::string l = Trim(raw);
        if (l.empty())
            continue;
        const bool indented = raw[0] == ' ' || raw[0] == '\t';
        if (!indented)
        {
            std::istringstream s(l);
            std::string op;
            int dn = 0;
            s >> op >> dn;
            in = op == "dispatch" && dn == n;
        }
        if (in)
            out.push_back(l);
    }
    return out;
}

// --- Part 1: the recipe text of both manifests.
static void CheckRecipeManifest(const fs::path& path, unsigned fmt, const char* what)
{
    std::string text;
    if (!ReadFile(path, text))
    {
        printf("FAIL  %s: cannot read %s\n", what, path.string().c_str());
        ++g_fail;
        return;
    }
    const std::vector<std::string> lines = Lines(text);
    const std::string f = std::to_string(fmt);
    // The UI texture is the application's 8-bit R8G8B8A8 one in both packs (a tagged texture is copied raw: in the HDR10 part a
    // R10G10B10A2 slot would read its bytes as 10-bit fields and the UI came out as noise), the back buffer and HUD-less colour follow the swap chain.
    const std::string uf = "28";
    CHECK(HasLine(lines, "resource R162 tex {OW} {OH} 1 " + uf + " 4"), (std::string(what) + ": resource R162").c_str());
    CHECK(HasLine(lines, "resource R163 tex {OW} {OH} 1 " + f + " 4"), (std::string(what) + ": resource R163").c_str());
    CHECK(HasLine(lines, "role ui R162"), (std::string(what) + ": role ui R162").c_str());
    CHECK(HasLine(lines, "role backbuffer R163"), (std::string(what) + ": role backbuffer R163").c_str());
    // R162 / R163 carry no init data (the runtime stages them); the frames they replace do.
    CHECK(HasLine(lines, "resource R1 tex {OW} {OH} 1 " + f + " 4 init data/R1.bin"), (std::string(what) + ": R1 still init").c_str());
    // The blend dispatch (capture #43): the three UI slots bound plainly, no two-frame form left in it.
    const std::vector<std::string> body = DispatchBody(lines, 31);
    CHECK(!body.empty(), (std::string(what) + ": dispatch 31 found").c_str());
    CHECK(HasLine(body, "bind 8 R1 " + f), (std::string(what) + ": slot 8 = plain frame_cur").c_str());
    CHECK(HasLine(body, "bind 9 R162 " + uf), (std::string(what) + ": slot 9 = R162").c_str());
    CHECK(HasLine(body, "bind 10 R163 " + f), (std::string(what) + ": slot 10 = R163").c_str());
    CHECK(HasLine(body, "patch 0 14 ui_mode"), (std::string(what) + ": patch 0 14 ui_mode").c_str());
    bool byT = false;
    for (const std::string& l : body)
        if (l.compare(0, 4, "bind") == 0)
        {
            size_t ntok = 0;
            for (size_t p = 0, q = 0; p <= l.size(); p = q + 1)
            {
                q = l.find(' ', p);
                if (q == std::string::npos) q = l.size();
                if (q > p || (p == 0 && q == 0)) ++ntok;
                if (q == l.size()) break;
            }
            if (ntok >= 5) byT = true;   // bind <slot> <id> <fmt> <late id>: the two-frame form
        }
    CHECK(!byT, (std::string(what) + ": no two-frame bind left in dispatch 31").c_str());
    printf("%s: recipe text checked (%zu body lines)\n", what, body.size());
}

// --- Part 2: the rc43 mask in the recipes.
static void CheckRecipeMask(const fs::path& path, bool expectMask, const char* what)
{
    std::vector<uint8_t> bytes;
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
        {
            printf("FAIL  %s: cannot read %s\n", what, path.string().c_str());
            ++g_fail;
            return;
        }
        bytes.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    packbuild::Json root;
    if (!packbuild::ParseJson(bytes, root) || !root.Get("data"))
    {
        CHECK(false, (std::string(what) + ": parts.json is valid").c_str());
        return;
    }
    const packbuild::Json* rc = root.Get("data")->Get("data/rc43.bin");
    if (expectMask)
    {
        CHECK(rc != nullptr, (std::string(what) + ": rc43 entry").c_str());
        if (rc)
        {
            CHECK(rc->Str_("kind") == "intel_const", (std::string(what) + ": rc43 kind").c_str());
            CHECK(rc->Num_("dwords") == 18, (std::string(what) + ": rc43 dwords").c_str());
            const packbuild::Json* m = rc->Get("mask");
            CHECK(m && m->type == packbuild::Json::Arr && m->arr.size() == 2, (std::string(what) + ": rc43 mask has two dwords").c_str());
            if (m && m->type == packbuild::Json::Arr && m->arr.size() == 2)
            {
                CHECK(m->arr[0].num == 14 && m->arr[1].num == 16, (std::string(what) + ": rc43 mask = {14, 16}").c_str());
            }
        }
    }
    else
    {
        // the hdr\ recipe shares the parent's data/rc43.bin: it lists no root-constant part and masks nothing
        CHECK(rc == nullptr, (std::string(what) + ": no rc43 entry of its own").c_str());
        for (const auto& kv : root.Get("data")->obj)
            CHECK(kv.second.Get("mask") == nullptr, (std::string(what) + ": no mask in the hdr recipe").c_str());
    }
    printf("%s: recipe mask checked\n", what);
}

// --- Part 3: the tiny pack (the manifest shapes of dispatch 31, on the host).
namespace xp = xefgpack;

struct Mini
{
    // What the manifest of one variant holds.
    bool roles = true;     // role ui / role backbuffer lines
    bool patch = true;     // patch 0 14 ui_mode / patch 0 16 pass_index lines
    bool byT = false;      // slot 3 in the captured two-frame form (bind 3 R0 28 R1)
};

static fs::path g_dir;

static void Write(const std::string& name, const std::string& text)
{
    std::ofstream(g_dir / name, std::ios::binary) << text;
}

static bool LoadMini(const Mini& m, xp::Pack& p, std::string& err)
{
    fs::remove_all(g_dir);
    fs::create_directories(g_dir);
    std::string t = "pack 3\nsize 256 256 256 256\n"
                    "resource R0 tex 256 256 1 28 4\n"
                    "resource R1 tex 256 256 1 28 4\n"
                    "resource R2 tex 256 256 1 28 4\n"
                    "resource R3 tex 256 256 1 28 4\n"
                    "role frame_prev R0\n"
                    "role frame_cur R1\n";
    if (m.roles)
        t += "role ui R2\nrole backbuffer R3\n";
    t += "kernel 0 k00_a.ptx 64 1 1\n"
         "dispatch 0 4 4 1   # 43 per-t\n";
    if (m.patch)
        t += "  patch 0 14 ui_mode\n  patch 0 16 pass_index\n";
    t += "  bind 0 R1 28\n"
         "  bind 1 R2 28\n"
         "  bind 2 R3 28\n";
    t += m.byT ? "  bind 3 R0 28 R1\n" : "  bind 3 R0 28\n";
    t += "  cb 0 rc00.bin\n";
    // The PTX declares its parameters after p_desc (Pack::Load reads them: p_s<slot> descriptors, then p_cb<reg>);
    // the mini pack's dispatch binds slots 0-3 and cb 0 (72 bytes, like the real rc43).
    Write("k00_a.ptx", ".version 7.0\n.target sm_80\n.entry dxil_main(\n .param .b64 p_desc\n .param .b8 p_s0[48]\n"
                       " .param .b8 p_s1[48]\n .param .b8 p_s2[48]\n .param .b8 p_s3[48]\n .param .b8 p_cb0[72]\n)\n{\n ret;\n}\n");
    // rc00.bin: 18 dwords like the real rc43 - dword 14 = 1 (the captured UI mode), dword 16 = 1 (a pass index)
    uint32_t rc[18] = {};
    rc[10] = 128; rc[11] = 72; rc[12] = 256; rc[13] = 256; rc[14] = 1; rc[16] = 1; rc[17] = 128;
    Write("rc00.bin", std::string(reinterpret_cast<const char*>(rc), sizeof(rc)));
    Write("manifest.txt", t);
    const bool ok = p.Load(g_dir.string());
    err = p.error;
    return ok;
}

// A patch writes the BUILT cb blob (the kernel argument), not the parsed constant (xefg_pack.h SetConstants
// writes d.blobs via d.cbBlob; PatchValue reads the parsed d.cbs - the captured value). The blob exists once
// PrepareArgs has run; this reads dword `dw` of dispatch `di`'s cb register `reg`.
static uint32_t BlobDword(const xp::Pack& p, size_t di, int reg, unsigned dw)
{
    if (di >= p.disp.size())
        return 0xDEADDEAD;
    const xp::Dispatch& d = p.disp[di];
    const auto it = d.cbBlob.find(reg);
    if (it == d.cbBlob.end() || d.blobs.size() <= it->second)
        return 0xDEADDEAD;
    const std::vector<uint8_t>& b = d.blobs[it->second];
    uint32_t u = 0;
    if (b.size() >= (static_cast<size_t>(dw) + 1) * 4)
        memcpy(&u, b.data() + static_cast<size_t>(dw) * 4, 4);
    return u;
}

// The trivial descriptor filler PrepareArgs needs (no resource is read here; the binds only feed the descriptors).
static bool NullDesc(const xp::Bind&, uint8_t*) { return true; }

static void CheckMini()
{
    using namespace xp;
    // --- the full shape (the dispatch-31 shape of the recipe)
    {
        Mini m;
        Cuda cu;
        Pack p(cu);
        std::string err;
        CHECK(LoadMini(m, p, err), "mini: the full shape loads");
        if (!err.empty() && g_fail) printf("      (%s)\n", err.c_str());
        const int rUi = p.Role("ui"), rBb = p.Role("backbuffer");
        CHECK(rUi == p.Find("R2") && rUi >= 0, "mini: role ui resolves (HasUiInputs true)");
        CHECK(rBb == p.Find("R3") && rBb >= 0, "mini: role backbuffer resolves");
        CHECK(p.HasPatch("ui_mode"), "mini: HasPatch(\"ui_mode\")");
        CHECK(!p.disp.empty() && p.disp[0].patches.size() == 2, "mini: the dispatch holds both patches");
        if (!p.disp.empty())
            for (const Patch& q : p.disp[0].patches)
                if (q.name == "ui_mode")
                    CHECK(q.reg == 0 && q.dword == 14, "mini: the ui_mode patch is cb 0 dword 14");
        CHECK(p.PrepareArgs(NullDesc), "mini: PrepareArgs fills the argument blobs");
        // SetUiMode's call: SetPatchBits("ui_mode", mode) writes the dword (own.h:269-273)
        p.SetPatchBits("ui_mode", 4);
        CHECK(BlobDword(p, 0, 0, 14) == 4, "mini: SetPatchBits(\"ui_mode\", 4) writes the cb blob's dword 14");
        // SetPass must not disturb it (SetPass writes the other patches only), and writes pass_index
        p.SetPass(0.25f, 1, 1.0f, 1.0f);
        CHECK(BlobDword(p, 0, 0, 14) == 4, "mini: SetPass leaves ui_mode alone");
        CHECK(BlobDword(p, 0, 0, 16) == 1, "mini: SetPass writes pass_index into the blob");
    }
    // --- the silent no-op the fix closes: without the patch, SetPatchBits does nothing
    {
        Mini m;
        m.patch = false;
        Cuda cu;
        Pack p(cu);
        std::string err;
        CHECK(LoadMini(m, p, err), "mini: the no-patch shape loads");
        CHECK(!p.HasPatch("ui_mode"), "mini: HasPatch false without the patch line");
        CHECK(p.PrepareArgs(NullDesc), "mini: PrepareArgs fills the argument blobs (no patch)");
        p.SetPatchBits("ui_mode", 4);
        CHECK(BlobDword(p, 0, 0, 14) == 1, "mini: without the patch dword 14 keeps its captured value (the silent no-op)");
    }
    // --- the fallback: no roles -> Role < 0 (own.h:813-814 forces rUi = rBb = -1 -> mode 1)
    {
        Mini m;
        m.roles = false;
        Cuda cu;
        Pack p(cu);
        std::string err;
        CHECK(LoadMini(m, p, err), "mini: the no-roles shape loads");
        CHECK(p.Role("ui") < 0 && p.Role("backbuffer") < 0, "mini: roles absent -> Role < 0 (mode 1 fallback)");
        CHECK(p.HasPatch("ui_mode"), "mini: the patch survives without the roles (the runtime gates on rUi)");
    }
    // --- the two-frame form parses as it did before (the form the edit map offered for slot 8)
    {
        Mini m;
        m.byT = true;
        Cuda cu;
        Pack p(cu);
        std::string err;
        CHECK(LoadMini(m, p, err), "mini: the byT shape loads");
        if (!p.disp.empty() && p.disp[0].binds.size() >= 4)
        {
            const Bind& b = p.disp[0].binds[3];
            CHECK(b.byT[0] == p.Find("R0") && b.byT[1] == p.Find("R1"), "mini: byT[0] / byT[1] parsed");
            CHECK(b.res == b.byT[0], "mini: res starts at byT[0]");
            p.SetPass(0.75f, 0, 1.0f, 1.0f);
            CHECK(p.disp[0].binds[3].res == p.Find("R1"), "mini: SetPass at t >= 0.5 picks byT[1]");
        }
        else
            CHECK(false, "mini: the byT bind is there");
    }
}

// --- Part 4: the full pack, built in memory like f5low.dll does (the recipe from f5low.dll's resource 102).
static void CheckBuilt(const std::wstring& libxess, const std::wstring& dllPath)
{
    using namespace xp;
    HMODULE m = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (!m)
    {
        CHECK(false, "built: f5low.dll opens as a data file");
        return;
    }
    const HRSRC res = FindResourceW(m, MAKEINTRESOURCEW(102), MAKEINTRESOURCEW(10));
    const uint8_t* bytes = res ? static_cast<const uint8_t*>(LockResource(LoadResource(m, res))) : nullptr;
    if (!bytes)
    {
        CHECK(false, "built: the recipe (resource 102) is in f5low.dll");
        FreeLibrary(m);
        return;
    }
    packbuild::Bundle bundle;
    std::string err;
    if (!packbuild::ParseBundle(bytes, SizeofResource(m, res), bundle, &err))
    {
        CHECK(false, "built: the bundle parses");
        printf("      (%s)\n", err.c_str());
        FreeLibrary(m);
        return;
    }
    FreeLibrary(m);
    const auto parts = bundle.find("i0/parts.json");
    const auto tmpl = bundle.find("i0/manifest.tmpl");
    if (parts == bundle.end() || tmpl == bundle.end())
    {
        CHECK(false, "built: the bundle has the i0 recipe");
        return;
    }
    packbuild::IntelFileSource src(libxess, parts->second, tmpl->second);
    packbuild::Request req;
    req.libxessPath = libxess;
    req.own = &bundle;
    req.data = &src;
    std::shared_ptr<const packbuild::Files> files;
    packbuild::Report rep;
    if (!packbuild::BuildInMemory(req, files, err, &rep))
    {
        CHECK(false, "built: the pack builds in memory");
        printf("      (%s)\n", err.c_str());
        return;
    }
    printf("built: %zu files, %.1f MB (format %d)\n", files->size(), static_cast<double>(rep.bytes) / 1e6, packbuild::kFormatVersion);
    SetBuiltFiles(std::const_pointer_cast<const PackFiles>(files));

    // One pass over both parts: the SDR pack and its hdr\ part.
    for (int hdr = 0; hdr < 2; ++hdr)
    {
        const std::string what = hdr ? "hdr" : "sdr";
        const std::string dir = hdr ? std::string(kBuiltDir) + "\\hdr" : std::string(kBuiltDir);
        Cuda cu;
        Pack p(cu);
        p.allowNativeOnly = true;
        if (!p.Load(dir))
        {
            CHECK(false, (what + ": the built pack loads").c_str());
            printf("      (%s)\n", p.error.c_str());
            continue;
        }
        const unsigned fmt = hdr ? 24 : 28;
        const int rUi = p.Role("ui"), rBb = p.Role("backbuffer");
        CHECK(rUi >= 0 && rBb >= 0, (what + ": the roles resolve (HasUiInputs)").c_str());
        if (rUi >= 0)
        {
            const Resource& r = p.res[rUi];
            CHECK(r.tex && r.w == 2560 && r.h == 1440 && r.dxgi == 28 && r.texel == 4,
                  (what + ": R162 is a 2560x1440 frame texture").c_str());
            CHECK(r.init.empty(), (what + ": R162 carries no init data").c_str());
        }
        if (rBb >= 0)
        {
            const Resource& r = p.res[rBb];
            CHECK(r.tex && r.w == 2560 && r.h == 1440 && r.dxgi == fmt && r.texel == 4,
                  (what + ": R163 is a 2560x1440 frame texture").c_str());
            CHECK(r.init.empty(), (what + ": R163 carries no init data").c_str());
        }
        // The blend dispatch: the one carrying the ui_mode patch.
        const Dispatch* blend = nullptr;
        for (const Dispatch& d : p.disp)
            for (const Patch& q : d.patches)
                if (q.name == "ui_mode")
                {
                    blend = &d;
                    break;
                }
        CHECK(blend != nullptr, (what + ": a dispatch carries the ui_mode patch").c_str());
        if (!blend)
            continue;
        const Bind* b8 = nullptr;
        const Bind* b9 = nullptr;
        const Bind* b10 = nullptr;
        for (const Bind& b : blend->binds)
        {
            if (b.slot == 8) b8 = &b;
            if (b.slot == 9) b9 = &b;
            if (b.slot == 10) b10 = &b;
        }
        CHECK(b8 && b9 && b10, (what + ": slots 8 / 9 / 10 are bound").c_str());
        if (b8)
            CHECK(b8->res == p.Find("R1") && b8->byT[0] < 0 && b8->byT[1] < 0 && b8->fmt == fmt,
                  (what + ": slot 8 = plain frame_cur").c_str());
        if (b9)
            CHECK(b9->res == p.Find("R162") && b9->byT[0] < 0 && b9->byT[1] < 0 && b9->fmt == 28,
                  (what + ": slot 9 = plain R162").c_str());
        if (b10)
            CHECK(b10->res == p.Find("R163") && b10->byT[0] < 0 && b10->byT[1] < 0 && b10->fmt == fmt,
                  (what + ": slot 10 = plain R163").c_str());
        // The captured root constants: the masked dwords zero, the size words intact (the recipe's rc43).
        auto it = blend->cbs.find(0);
        CHECK(it != blend->cbs.end() && it->second.size() >= 72, (what + ": the blend's cb 0 holds 18 dwords").c_str());
        if (it != blend->cbs.end() && it->second.size() >= 72)
        {
            uint32_t d[18];
            memcpy(d, it->second.data(), 72);
            CHECK(d[14] == 0, (what + ": rc43 dword 14 (ui mode) is masked to 0").c_str());
            CHECK(d[16] == 0, (what + ": rc43 dword 16 (pass index) is masked to 0").c_str());
            CHECK(d[10] == 1280 && d[11] == 720 && d[12] == 2560 && d[13] == 1440 && d[17] == 1280,
                  (what + ": the captured size dwords are intact").c_str());
        }
        // The runtime's call on the built pack (SetUiMode -> SetPatchBits).
        CHECK(p.PrepareArgs(NullDesc), (what + ": PrepareArgs fills the argument blobs").c_str());
        p.SetPatchBits("ui_mode", 5);
        CHECK(BlobDword(p, static_cast<size_t>(blend - p.disp.data()), 0, 14) == 5,
              (what + ": SetPatchBits(\"ui_mode\", 5) works on the built pack").c_str());
    }
}

// Part 5 - the UI composition decisions that need no GPU (src/ui_rules.h).
static void CheckRules()
{
    using namespace xefgown;
    // frames API: hudless alone never changes the mode; the host's opt-in and a pack with UI inputs do
    CHECK(FramesUiMode(true, true, false) == 1, "frames: hudless given, host did not opt in -> mode 1");
    CHECK(FramesUiMode(true, false, true) == 1, "frames: pack without UI inputs -> mode 1");
    CHECK(FramesUiMode(false, true, true) == 1, "frames: no hudless -> mode 1");
    CHECK(FramesUiMode(true, true, true) == 4, "frames: hudless + opt-in + UI inputs -> mode 4");
    // UI texture format: HDR10 swap chain (family 3) takes only R8G8B8A8; 8-bit chains the same family
    CHECK(UiTextureFamilyOk(1, 3), "HDR10: R8G8B8A8 UI ok");
    CHECK(!UiTextureFamilyOk(3, 3), "HDR10: R10G10B10A2 UI refused");
    CHECK(!UiTextureFamilyOk(2, 3), "HDR10: B8G8R8A8 UI refused");
    CHECK(!UiTextureFamilyOk(0, 3), "HDR10: other format refused");
    CHECK(UiTextureFamilyOk(1, 1) && UiTextureFamilyOk(2, 2), "SDR: same family ok");
    CHECK(!UiTextureFamilyOk(2, 1) && !UiTextureFamilyOk(1, 2) && !UiTextureFamilyOk(3, 1), "SDR: other family refused");
    CHECK(AutoUiMode(true, true, false) == 3 && AutoUiMode(true, false, false) == 4 && AutoUiMode(false, true, false) == 2 &&
              AutoUiMode(false, false, false) == 1,
          "AUTO on SDR as Intel");
    CHECK(AutoUiMode(true, true, true) == 4 && AutoUiMode(true, false, true) == 4 && AutoUiMode(false, true, true) == 1 &&
              AutoUiMode(false, false, true) == 1,
          "AUTO on HDR10 never takes the UI texture modes");
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2)
    {
        printf("usage: pack_ui_test <repo root> [libxess_fg.dll] [f5low.dll]\n");
        return 1;
    }
    const fs::path root(argv[1]);
    g_dir = fs::temp_directory_path() / "f5low_pack_ui_test";

    CheckRecipeManifest(root / "recipe" / "i0" / "manifest.tmpl", 28, "sdr");
    CheckRecipeManifest(root / "recipe" / "i0" / "hdr" / "manifest.tmpl", 24, "hdr");
    CheckRecipeMask(root / "recipe" / "i0" / "parts.json", true, "i0 parts.json");
    CheckRecipeMask(root / "recipe" / "i0" / "hdr" / "parts.json", false, "hdr parts.json");
    CheckMini();
    CheckRules();
    if (argc >= 4)
        CheckBuilt(argv[2], argv[3]);
    else
        printf("part 4 (the full built pack) skipped: no libxess_fg.dll / f5low.dll given\n");

    printf("%d checks, %d failed\n", g_run, g_fail);
    fs::remove_all(g_dir);
    return g_fail ? 2 : 0;
}