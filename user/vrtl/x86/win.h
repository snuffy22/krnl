// vrtl: Win32 (PE32 / Win9x) user-space compatibility layer (clearly separate from DOS & Linux)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "../console.h"
#include "../sound_out.h"
#include "machine.h"
#include "window.h"

#include <dirent.h>
#include <stdint.h>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct stat;

namespace vrtl {

class Win final : public Firmware {
public:
    Win(Vm& vm, Console& console, bool allow_window = true, bool allow_sound = true);
    ~Win();

    // True when `path` is a valid 32-bit x86 (i386) PE32 executable ("MZ" + "PE\0\0" + 0x014C + 0x010B).
    static bool is_pe32(const char* path);
    // True when `path` is a valid 16-bit Windows NE executable ("MZ" + "NE").
    static bool is_ne16(const char* path);

    bool start(Machine& machine, const char* path, int argc, char* const* argv, uint32_t tsc_max_mhz = 0);
    void add_drive(char letter, const char* host_path, bool is_cdrom = false, bool read_only = false);
    int exit_code() const { return _exit_code; }

    // Firmware overrides (uses flat 32-bit user-mode arena + FS TEB + INT 0x80 API thunks)
    void service(Machine&, abi::x86::VmRegs&) override {}
    void video_service(Machine&, abi::x86::VmRegs&, uint8_t) override {}
    void type(Machine&, uint8_t) override {}
    bool room(Machine&) const override { return false; }
    bool linux_user() const override { return true; }
    uint8_t* user_host_base() const override { return _base; }
    uint64_t user_arena_size() const override { return _arena_size; }
    bool user_exception(abi::x86::VmRegs&, uint32_t, uint32_t, bool = false) override;
    bool user_syscall(Machine& machine, abi::x86::VmRegs& regs, bool mode64) override;
    uint32_t user_run_limit_us() const override;
    bool user_timer(Machine& machine, abi::x86::VmRegs& regs) override;
    bool in_fx_trampoline(const abi::x86::VmRegs& regs) const;
    int  user_syscall_fast(Machine& machine, abi::x86::VmRun& run) override;
    bool user_segment(uint16_t sel, abi::x86::VmSeg& out) const override;

    // Fixed guest virtual address map (inside flat arena, default 64 MiB+)
    static constexpr uint32_t kTebVa         = 0x00010000u;
    static constexpr uint32_t kPebVa         = 0x00011000u;
    static constexpr uint32_t kProcDataVa    = 0x00012000u; // cmdline, env, startup strings
    static constexpr uint32_t kGdtVa         = 0x00014000u; // 32-bit GDT for VT-x / SVM hardware VM
    static constexpr uint32_t kPdVa          = 0x00015000u; // 4 MiB PSE identity Page Directory for VT-x / SVM
    static constexpr uint32_t kThunkBaseVa   = 0x00020000u; // API & COM trap stubs (96 KiB)
    static constexpr uint32_t kThunkLimitVa  = 0x00038000u;
    static constexpr uint32_t kComVtableVa   = 0x00038000u; // COM vtables & scratch (32 KiB)
    static constexpr uint32_t kComVtableLim  = 0x00040000u;
    static constexpr uint32_t kStackBaseVa   = 0x00300000u; // 1 MiB stack [0x300000..0x3FF000]
    static constexpr uint32_t kStackTopVa    = 0x003FF000u;
    static constexpr uint32_t kExeDefaultVa  = 0x00400000u; // Standard PE32 .exe ImageBase
    static constexpr uint32_t kDllRegionVa   = 0x01800000u; // Guest DLLs (Storm.dll, etc.)
    static constexpr uint32_t kHeapRegionVa  = 0x02800000u; // VirtualAlloc / Heap / Surfaces

    static constexpr uint16_t kCsSel = 0x23u;
    static constexpr uint16_t kDsSel = 0x2Bu;
    static constexpr uint16_t kFsSel = 0x3Bu; // TEB segment

    static constexpr uint32_t kApiCallbackReturn = 0x00FFFFFFu;
    static constexpr uint32_t kApiThreadExit     = 0x00FFFFFEu;
    static constexpr uint32_t kApiDialogLoop     = 0x00FFFFFDu;
    static constexpr uint32_t kApiWin16CbReturn  = 0x00FFFFFCu;
    static constexpr uint32_t kApiWin16Base      = 0x00FE0000u;

    // Guest memory accessors (bounds-checked against _arena_size)
    uint8_t* gptr(uint32_t va, uint32_t len = 1u) const;
    uint8_t  rd8(uint32_t va) const;
    uint16_t rd16(uint32_t va) const;
    uint32_t rd32(uint32_t va) const;
    void     wr8(uint32_t va, uint8_t v);
    void     wr16(uint32_t va, uint16_t v);
    void     wr32(uint32_t va, uint32_t v);
    std::string read_cstr(uint32_t va, size_t max_len = 4096u) const;
    std::string read_wstr_ascii(uint32_t va, size_t max_chars = 2048u) const;
    uint32_t write_cstr(uint32_t va, uint32_t cap, const std::string& s);
    uint32_t write_wstr_ascii(uint32_t va, uint32_t cap_chars, const std::string& s);
    uint32_t arg(const abi::x86::VmRegs& regs, uint32_t index) const;
    std::string format_printf(const std::string& fmt, uint32_t va_list_ptr) const;

    // Arena virtual & heap memory management
    uint32_t vm_alloc(uint32_t prefer_va, uint32_t size, uint32_t align = 4096u);
    bool     vm_free(uint32_t va);
    uint32_t heap_alloc(uint32_t size, bool zero);
    uint32_t heap_realloc(uint32_t va, uint32_t new_size, bool zero);
    bool     heap_free(uint32_t va);
    uint32_t heap_size(uint32_t va) const;

    // API thunk registration & resolution
    using ApiFn = uint32_t (Win::*)(Machine&, abi::x86::VmRegs&);
    uint32_t register_api(const char* dll, const char* name, uint16_t ordinal, uint8_t arg_count, ApiFn fn, bool is_cdecl = false);
    uint32_t register_com_method(const char* label, uint8_t arg_count, ApiFn fn);
    uint32_t alloc_com_vtable(const std::vector<uint32_t>& method_stubs);
    uint32_t resolve_api(const std::string& dll_lower, const std::string& name, uint16_t ordinal, bool allow_stub = true);

    uint32_t win16_far_to_va(uint16_t sel, uint16_t off) const;

    // Guest stdcall callback chaining (WndProc / DllMain without nested interpreter recursion)
    void invoke_callback(abi::x86::VmRegs& regs, uint32_t fn_va, const uint32_t* args, uint32_t n_args, bool preserve_eax = false);

    // PE32 loader & DLL manager (win_pe.cc)
    struct Module {
        std::string name;       // lowercase basename, e.g. "kernel32.dll" or "starcraft.exe"
        std::string host_path;
        uint32_t base = 0;      // HMODULE
        uint32_t image_size = 0;
        uint32_t entry_va = 0;
        uint32_t rsrc_rva = 0;
        uint32_t rsrc_size = 0;
        uint32_t ref_count = 1;
        bool builtin = false;
        bool dll_main_done = false;
        std::unordered_map<std::string, uint32_t> exports_by_name;
        std::unordered_map<uint16_t, uint32_t>    exports_by_ord;
    };
    uint32_t load_pe_module(const std::string& host_path, const std::string& mod_name, bool is_exe,
                            std::vector<uint32_t>* init_dlls = nullptr);
    Module*  find_module_by_name(const std::string& name_lower);
    Module*  find_module_by_handle(uint32_t hmod);
    uint32_t get_proc_address(uint32_t hmod, const std::string& name, uint16_t ordinal);
    std::string translate_path(const std::string& win_path) const;

    // Host time & error helpers
    uint32_t tick_ms() const;
    uint64_t qpc_now() const;
    void set_last_error(uint32_t err);
    uint32_t last_error() const;

    // Window & audio pump helpers (called from PeekMessage / Flip / Sleep)
    void pump_window_events();
    void pump_window_events_throttled();
    void pump_timers();
    void present_ddraw_primary();
    void mix_dsound_audio();

    // Handle table
    enum class HandleKind : uint8_t {
        kNone = 0, kFile, kLegacyDevice, kMapping, kEvent, kMutex, kSemaphore, kFind, kRegKey,
        kWindow, kDc, kBitmap, kFont, kBrush, kPen, kResource, kRegion, kPalette, kThread,
        kMmio,
        kSocket,
        kDDraw, kDSurface, kDPalette, kDClipper, kD3DLegacy, kD3D7, kD3DDevice7, kD3DVertexBuf7, kGlContext, kDSound, kDSBuffer, kDInput, kDIDevice,
    };
    struct FindEntry {
        std::string name;
        uint32_t attrs = 0x20u;
        uint64_t size = 0;
    };
    struct FindState {
        std::vector<FindEntry> entries;
        size_t pos = 0;
    };
    struct WinMsg {
        uint32_t hwnd = 0, msg = 0, wparam = 0, lparam = 0, time = 0;
        int32_t pt_x = 0, pt_y = 0;
        uint32_t ch = 0;
        uint32_t target_tid = 0;
    };
    void push_msg(const WinMsg& m);
    void erase_msg_at(size_t idx) {
        if (idx >= _msg_queue.size()) return;
        if (idx == 0u) { _msg_queue.pop_front(); return; }
        for (size_t j = idx; j + 1u < _msg_queue.size(); ++j) _msg_queue[j] = _msg_queue[j + 1u];
        _msg_queue.pop_back();
    }
    bool has_msg_for_cur_thread() const {
        for (const WinMsg& m : _msg_queue) {
            if (msg_matches_filter(m, 0u, 0u, 0u)) return true;
        }
        return false;
    }
    void purge_thread_msgs(uint32_t tid) {
        if (!tid) return;
        for (size_t i = _msg_queue.size(); i-- > 0;) {
            if (_msg_queue[i].target_tid == tid) erase_msg_at(i);
        }
    }
    struct WinClass {
        std::string name;
        uint32_t style = 0;
        uint32_t wndproc = 0;
        uint32_t hinstance = 0;
        uint32_t hbrush = 0;
        uint16_t atom = 0;
    };
    struct WinWnd {
        uint32_t owner_tid = 0;
        std::string class_name;
        std::string title;
        uint32_t wndproc = 0;
        uint32_t style = 0, ex_style = 0;
        int32_t x = 0, y = 0, w = 640, h = 480;
        bool visible = false;
        bool enabled = true;
        uint32_t user_data = 0;
        uint32_t parent = 0;
        uint32_t ctrl_id = 0;
        uint32_t hinstance = 0;
        uint8_t  extra[64]{};
        std::vector<uint32_t> win16_underlay;
        uint32_t underlay_width = 0;
        uint32_t underlay_x = 0, underlay_y = 0;
        int32_t restore_x = 0, restore_y = 0, restore_w = 0, restore_h = 0;
        std::vector<uint32_t> children;
    };
    struct DDrawSurface {
        uint32_t com_va = 0;
        uint32_t width = 640, height = 480, bpp = 8, pitch = 640;
        uint32_t caps = 0;
        uint32_t pixel_va = 0;
        uint32_t palette_handle = 0;
        uint32_t back_handle = 0; // attached backbuffer surface handle
        uint32_t color_key_src = 0;
        uint32_t pf_flags = 0;
        uint32_t r_mask = 0, g_mask = 0, b_mask = 0, a_mask = 0;
        uint32_t gl_tex = 0;
        bool gl_tex_dirty = true;
        bool has_src_ckey = false;
        bool locked = false;
        uint32_t lock_y0 = 0, lock_y1 = 0;
        uint64_t dirty_bands = ~0ull;
        uint32_t ref_count = 1;
    };
    struct DDrawPalette {
        uint32_t com_va = 0;
        uint32_t entries[256]{}; // 0x00RRGGBB
        uint32_t ref_count = 1;
    };
    struct DSoundBuffer {
        uint32_t spatial_va = 0;
        bool ctrl3d = false;
        uint32_t original_rate = 22050;
        // DS3DLISTENER in guest DWORDs, facing +Z with +Y up and unit factors.
        uint32_t spatial[16] = {64, 0,0,0, 0,0,0, 0,0,0x3f800000, 0,0x3f800000,0,
                                 0x3f800000, 0x3f800000, 0x3f800000};
        uint32_t pending[16]{};
        uint32_t deferred = 0;
        uint32_t com_va = 0;
        uint32_t data_va = 0;
        uint32_t size = 0;
        uint32_t rate = 22050;
        uint16_t channels = 1;
        uint16_t bits = 16;
        uint32_t play_pos = 0;
        uint16_t play_frac = 0; // Low 16 bits of the source frame position between mixer callbacks.
        int32_t  volume_mb = 0; // millibels (-10000..0)
        int32_t  pan_mb = 0;    // millibels (-10000..10000)
        bool     playing = false;
        bool     looping = false;
        bool     primary = false;
        bool     primary_written = false;
        uint32_t ref_count = 1;
    };
    struct GdiBitmap {
        uint32_t bits_va = 0;
        uint32_t width = 0, height = 0, bpp = 8, pitch = 0;
        bool     top_down = false;
        bool     owns_bits = true;
        bool     mono = false;
        uint32_t palette[256]{}; // 0x00RRGGBB
    };
    struct HandleObj {
        HandleKind kind = HandleKind::kNone;
        int fd = -1;
        uint32_t aux0 = 0, aux1 = 0, aux2 = 0;
        uint32_t mouse_sequence = 0;
        uint32_t temp_bmp = 0u;
        int32_t  rgn_l = 0, rgn_t = 0, rgn_r = 0, rgn_b = 0; // kRegion rect
        uint32_t text_color = 0x00000000u; // COLORREF (0x00BBGGRR), Win32 default black
        uint32_t bk_color = 0x00FFFFFFu;   // COLORREF (0x00BBGGRR), Win32 default white
        uint32_t bk_mode = 2u;             // OPAQUE=2, TRANSPARENT=1
        uint32_t font_h = 0u;              // selected HFONT for kDc
        uint32_t text_align = 0;
        uint32_t brush_h = 0x80000000u;    // WHITE_BRUSH (Win32 default)
        uint32_t pen_h = 0x80000007u;      // BLACK_PEN (Win32 default)
        int32_t  cur_x = 0, cur_y = 0;     // current pen position for kDc
        uint32_t map_mode = 1u;            // MM_TEXT = 1 for kDc
        uint32_t rop2 = 13u;               // R2_COPYPEN = 13 for kDc
        int32_t  brush_org_x = 0, brush_org_y = 0;
        uint32_t key_sequence = 0;
        bool flag0 = false, flag1 = false;
        std::string str0;
        bool mmio_owned = false;
        std::unique_ptr<FindState> find;
        std::unique_ptr<WinWnd> wnd;
        std::unique_ptr<GdiBitmap> dib;
        uint32_t legacy_com = 0;
        std::unique_ptr<DDrawSurface> dds;
        std::unique_ptr<DDrawPalette> ddp;
        std::unique_ptr<DSoundBuffer> dsb;
    };
    static constexpr uint64_t kind_bit(HandleKind k) { return 1ull << static_cast<uint32_t>(k); }
    uint32_t alloc_handle(HandleObj&& obj);
    HandleObj* get_handle(uint32_t h, HandleKind expect = HandleKind::kNone);
    bool close_handle(uint32_t h);
    bool close_handle_kind(uint32_t h, uint64_t kind_mask);

    // Subsystem registration hooks (implemented in separate .cc files)
    void register_kernel32();
    void register_advapi32();
    void register_user32();
    void register_gdi32();
    void register_winmm();
    void register_wsock32();
    void register_dx();
    void register_gl();
    void register_d3d();
    void register_compat();
    void register_dialogs();

    // Hardware 3D (libGL) context lifecycle & DirectDraw 2D/3D presentation bridge
    bool ensure_gl_context(uint32_t w, uint32_t h);
    void destroy_gl_context();
    void d3d_shutdown();
    void present_ddraw_via_gl(const uint32_t* argb_pixels, uint32_t w, uint32_t h);
    void d3d_on_surface_release(DDrawSurface& s);
    void d3d_on_ddraw_blt(uint32_t dst_h, uint32_t src_h, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                          int32_t sx, int32_t sy, int32_t sw, int32_t sh, bool use_ckey);
    bool d3d_on_ddraw_flip();
    void d3d_upload_surface_tex(DDrawSurface& s);
    uint32_t dx_alloc_com(uint32_t vtable_va, uint32_t handle);
    struct D3dState;

    // Cooperative guest multithreading & modal dialog loop helpers
    bool yield_thread(Machine& machine, abi::x86::VmRegs& regs, bool force = false, size_t preferred = static_cast<size_t>(-1));
    void exit_current_thread(Machine& machine, abi::x86::VmRegs& regs, uint32_t code);
    void handle_dialog_loop(Machine& machine, abi::x86::VmRegs& regs);
    void render_active_dialog();
    void maybe_render_active_dialog(bool force = false);
    void present_gdi_bitmap(const GdiBitmap& src, int32_t dx, int32_t dy, int32_t w, int32_t h, int32_t sx, int32_t sy,
                            uint32_t rop = 0x00CC0020u, uint32_t fg_colorref = 0x00000000u, uint32_t bg_colorref = 0x00FFFFFFu,
                            uint32_t pat_colorref = 0x00000000u);
    void present_gdi_bitmap_stretch(const GdiBitmap& src, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                                    int32_t sx, int32_t sy, int32_t sw, int32_t sh);
    void ensure_pic(uint32_t w, uint32_t h);
    void present_pic_band(uint32_t y0, uint32_t y1, bool full = false);
    uint32_t resolve_brush_colorref(uint32_t hbr, bool& is_null);
    uint32_t create_bitmap_from_dib(const uint8_t* raw, size_t sz, uint32_t hdr_off, uint32_t pix_off);
    uint32_t load_bitmap_resource(uint32_t hinst, uint32_t name_id, const std::string& name_str);

    uint32_t find_pe_resource(uint32_t hmod, uint32_t type_id, const std::string& type_name,
                              uint32_t name_id, const std::string& res_name, uint32_t& out_size) const;
    uint32_t register_native_stub(const char* dll, const char* name, const uint8_t* code, size_t len, uint16_t ordinal = 0);

    // Sandboxed drive-relative filesystem helpers (win_pe.cc)
    struct ResolvedPath {
        int root_fd = -1;
        char drive = 'C';
        std::string root_path;
        std::vector<std::string> comps;
        bool read_only = false;
        bool valid = false;
    };
    ResolvedPath resolve_win_path(const std::string& win_path) const;
    int  open_dir_nofollow(const ResolvedPath& rp, size_t count, std::string* resolved_path = nullptr) const;
    int  win_open(const std::string& win_path, int flags, uint32_t mode, bool write_intent,
                  bool* out_ro = nullptr, bool* out_is_dir = nullptr) const;
    bool win_stat(const std::string& win_path, struct stat& st, bool* out_ro = nullptr) const;
    bool win_unlink(const std::string& win_path, bool* out_ro = nullptr) const;
    bool win_mkdir(const std::string& win_path, uint32_t* out_err = nullptr) const;
    bool win_rmdir(const std::string& win_path, bool* out_ro = nullptr) const;
    bool win_rename(const std::string& src_win, const std::string& dst_win, bool* out_ro = nullptr) const;
    bool win_find_entries(const std::string& dir_win, const std::string& pattern, FindState& out) const;
    uint32_t load_pe_module_fd(int fd, const std::string& host_path, const std::string& mod_name, bool is_exe,
                               std::vector<uint32_t>* init_dlls = nullptr);
    bool resolve_reg_key(uint32_t hkey, std::string& out_base) const;
    int  get_socket_fd(uint32_t h);

    // Shared helpers
    static std::string to_lower(const std::string& s);
    static bool wildcard_match(const char* pat, const char* str);
    void load_registry();
    void save_registry() const;
    void flush_registry();

private:
    enum class ThunkMode : uint8_t { kFast = 0, kFullIfMt, kFull };
    struct ThunkEntry {
        std::string dll;
        std::string name;
        uint16_t ordinal = 0;
        uint8_t arg_count = 0;
        bool is_cdecl = false;
        ThunkMode mode = ThunkMode::kFast;
        uint32_t stub_va = 0;
        ApiFn fn = nullptr;
    };
    struct VmBlock {
        uint32_t va = 0, size = 0;
        bool free = false;
    };
    static constexpr uint32_t kHeapNoNode = 0u;
    static constexpr uint32_t kHeapBins = 28u;
    struct HeapNode {
        uint32_t va = 0, size = 0;
        uint32_t prev_phys = kHeapNoNode, next_phys = kHeapNoNode;
        uint32_t prev_free = kHeapNoNode, next_free = kHeapNoNode;
        bool free = false;
    };
    static uint32_t heap_bin_for(uint32_t sz) {
        if (sz <= 16u) return 0u;
        const uint32_t b = 31u - static_cast<uint32_t>(__builtin_clz(sz)) - 4u;
        return b < kHeapBins ? b : (kHeapBins - 1u);
    }
    uint32_t heap_new_node();
    void heap_release_node(uint32_t idx);
    void heap_free_link(uint32_t idx);
    void heap_free_unlink(uint32_t idx);
    struct CallbackFrame {
        uint32_t exception_context = 0;
        uint32_t saved_rip = 0;
        uint32_t saved_rsp = 0;
        uint32_t saved_eax = 0;
        bool preserve_eax = false;
        uint32_t fn_va = 0;
        uint32_t arg0 = 0, arg1 = 0, arg2 = 0, arg3 = 0;
        uint32_t enum_next = 0, enum_flags = 0;
        bool enum_mouse = false;
        bool is_mm_timer = false;
        bool saved_sw_fpu = false;
        uint32_t saved_ecx = 0, saved_edx = 0, saved_flags = 0;
        uint32_t seh_hops = 0;
    };
    struct GuestThread {
        uint32_t tid = 1001u;
        uint32_t handle = 0u;
        uint32_t stack_base = 0u;
        uint32_t stack_size = 0u;
        uint32_t teb_va = 0u;
        uint32_t fx_va = 0u;
        uint16_t fs_sel = kFsSel;
        abi::x86::VmRegs regs{};
        std::vector<CallbackFrame> cb_frames;
        std::vector<uint32_t> tls_vals;
        uint32_t last_error = 0u;
        uint32_t suspend_count = 0u;
        bool alive = true;
        bool exited = false;
        uint32_t exit_code = 0u;
        uint32_t wait_handle = 0u;
        uint64_t semaphore_order = 0;
        std::vector<uint32_t> wait_handles;
        bool wait_all = false;
        uint32_t wait_cs = 0u;
        uint64_t sleep_until_ns = 0u;
        uint64_t wait_deadline_ns = 0u;
        bool quit_posted = false;
        uint32_t quit_code = 0u;
    };
    struct DlgCtrl {
        uint16_t id = 0;
        uint16_t atom = 0; // 0x80=BUTTON, 0x81=EDIT, 0x82=STATIC, 0x83=LISTBOX, 0x85=COMBOBOX, 0x86=PROGRESS
        int32_t  x = 0, y = 0, w = 0, h = 0;
        uint32_t style = 0;
        uint32_t hwnd = 0;
        std::string text;
        bool checked = false;
        uint32_t max_chars = 256u;
        int32_t  prog_min = 0;
        int32_t  prog_max = 100;
        int32_t  prog_pos = 0;
        int32_t  prog_step = 10;
    };
    struct DialogState {
        uint32_t hdlg = 0;
        uint32_t dlg_proc = 0;
        uint32_t saved_rip = 0;
        uint32_t saved_rsp = 0;
        int32_t  x = 80, y = 60, w = 480, h = 320;
        std::string title;
        std::vector<DlgCtrl> ctrls;
        int32_t focus_idx = -1;
        bool ended = false;
        uint32_t result = 0;
        bool dirty = true;
        std::vector<uint32_t> saved_bg;
        uint32_t saved_bg_w = 0, saved_bg_h = 0;
    };
    struct RegValue {
        uint32_t type = 1; // REG_SZ=1, REG_BINARY=3, REG_DWORD=4
        std::vector<uint8_t> data;
    };
    struct MappedView {
        uint32_t va = 0;
        uint32_t size = 0;
        int fd = -1;
        uint64_t offset = 0;
        bool writable = false;
    };
    struct WinTimer {
        uint32_t hwnd = 0;
        uint32_t id = 0;
        uint32_t interval_ms = 0;
        uint32_t next_fire_ms = 0;
        uint32_t timer_proc = 0;
    };
    struct MmTimer {
        uint32_t id = 0;
        uint32_t interval_ms = 16;
        uint32_t next_fire_ms = 0;
        uint32_t callback_va = 0;
        uint32_t user_data = 0;
        uint32_t flags = 0;
    };
    bool pump_mm_timers(Machine& machine, abi::x86::VmRegs& regs);

    uint32_t handle_ctrl_msg(DialogState& d, DlgCtrl& c, uint32_t msg, uint32_t wp, uint32_t lp);
    uint64_t _last_dlg_render_ns = 0;

    uint32_t emit_thunk_stub(uint32_t id, uint8_t arg_count, bool is_cdecl);
    static ThunkMode classify_thunk_mode(ApiFn fn);
    void register_fast_stubs();
    void sync_tls_teb(uint32_t id, uint32_t ret, uint32_t arg0);
    void start_dsound_worker();
    void stop_dsound_worker();
    void dsound_audio_loop();
    void advance_dsound_locked(uint64_t now, int16_t* out_pcm, uint32_t& out_frames, bool& need_start);
    uint32_t api_unimplemented(Machine&, abi::x86::VmRegs&);
    uint32_t api_def_wndproc(Machine&, abi::x86::VmRegs&);

    // --- Built-in DLL handlers ---
    // kernel32
    uint32_t k32_exit_process(Machine&, abi::x86::VmRegs&);
    uint32_t k32_terminate_process(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_last_error(Machine&, abi::x86::VmRegs&);
    uint32_t k32_set_last_error(Machine&, abi::x86::VmRegs&);
    uint32_t k32_virtual_alloc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_virtual_free(Machine&, abi::x86::VmRegs&);
    uint32_t k32_virtual_protect(Machine&, abi::x86::VmRegs&);
    uint32_t k32_virtual_query(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_process_heap(Machine&, abi::x86::VmRegs&);
    uint32_t k32_heap_create(Machine&, abi::x86::VmRegs&);
    uint32_t k32_heap_destroy(Machine&, abi::x86::VmRegs&);
    uint32_t k32_heap_alloc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_heap_realloc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_heap_free(Machine&, abi::x86::VmRegs&);
    uint32_t k32_heap_size(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_size(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_alloc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_realloc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_free(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_lock(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_unlock(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_memory_status(Machine&, abi::x86::VmRegs&);
    uint32_t open_file(const std::string&, uint32_t, uint32_t);
    uint32_t k32_open_file(Machine&, abi::x86::VmRegs&);
    uint32_t k32_open_process(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lopen(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lcreat(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lclose(Machine&, abi::x86::VmRegs&);
    uint32_t k32_llseek(Machine&, abi::x86::VmRegs&);
    uint32_t k32_hread(Machine&, abi::x86::VmRegs&);
    uint32_t k32_hwrite(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_file_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_read_file(Machine&, abi::x86::VmRegs&);
    uint32_t k32_write_file(Machine&, abi::x86::VmRegs&);
    uint32_t k32_set_file_pointer(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_file_size(Machine&, abi::x86::VmRegs&);
    uint32_t k32_device_io_control(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_file_type(Machine&, abi::x86::VmRegs&);
    uint32_t k32_flush_file_buffers(Machine&, abi::x86::VmRegs&);
    uint32_t k32_delete_file_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_directory_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_file_attributes_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_current_directory_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_set_current_directory_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_find_first_file_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_find_next_file_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_find_close(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_file_mapping_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_map_view_of_file(Machine&, abi::x86::VmRegs&);
    uint32_t k32_unmap_view_of_file(Machine&, abi::x86::VmRegs&);
    uint32_t k32_close_handle(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_std_handle(Machine&, abi::x86::VmRegs&);
    uint32_t k32_write_console_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_module_handle_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_add_atom_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_module_handle_w(Machine&, abi::x86::VmRegs&);
    std::string module_path(const std::string& path, const std::string& name) const;
    uint32_t k32_get_module_filename_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_load_library_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_free_library(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_proc_address(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_command_line_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_char_upper_buff_a(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_open(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_close(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_seek(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_read(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_set_info(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_info(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_descend(Machine&, abi::x86::VmRegs&);
    uint32_t mmio_ascend(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_out_get_volume(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_command_line_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_env_strings_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_free_env_strings_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_process_version(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_startup_info_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_version(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_version_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_tick_count(Machine&, abi::x86::VmRegs&);
    uint32_t k32_qpc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_qpf(Machine&, abi::x86::VmRegs&);
    uint32_t k32_sleep(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_system_time(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_local_time(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_current_process(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_current_process_id(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_current_thread(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_current_thread_id(Machine&, abi::x86::VmRegs&);
    uint32_t k32_tls_alloc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_tls_free(Machine&, abi::x86::VmRegs&);
    uint32_t k32_tls_get_value(Machine&, abi::x86::VmRegs&);
    uint32_t k32_tls_set_value(Machine&, abi::x86::VmRegs&);
    uint32_t k32_init_cs(Machine&, abi::x86::VmRegs&);
    uint32_t k32_enter_cs(Machine&, abi::x86::VmRegs&);
    uint32_t k32_leave_cs(Machine&, abi::x86::VmRegs&);
    uint32_t k32_noop_cs(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_event_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_set_event(Machine&, abi::x86::VmRegs&);
    uint32_t k32_reset_event(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_mutex_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_release_mutex(Machine&, abi::x86::VmRegs&);
    uint32_t k32_wait_single(Machine&, abi::x86::VmRegs&);
    uint32_t k32_interlocked_inc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_interlocked_dec(Machine&, abi::x86::VmRegs&);
    uint32_t k32_interlocked_xchg(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_acp(Machine&, abi::x86::VmRegs&);
    uint32_t k32_mb_to_wc(Machine&, abi::x86::VmRegs&);
    uint32_t k32_wc_to_mb(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_drive_type_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_disk_free_space_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_volume_info_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_system_info(Machine&, abi::x86::VmRegs&);
    uint32_t k32_output_debug_string_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrlen_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrcpy_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrcat_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrcmpi_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_is_bad_ptr(Machine&, abi::x86::VmRegs&);
    uint32_t k32_ret_zero(Machine&, abi::x86::VmRegs&);
    uint32_t _priority_class = 0x20u; // NORMAL_PRIORITY_CLASS
    uint32_t k32_get_priority_class(Machine&, abi::x86::VmRegs&) { return _priority_class; }
    uint32_t k32_set_priority_class(Machine&, abi::x86::VmRegs& regs) { _priority_class = arg(regs, 1); return 1u; }
    uint32_t k32_ret_one(Machine&, abi::x86::VmRegs&);
    uint32_t k32_ret_two(Machine&, abi::x86::VmRegs&);
    uint32_t k32_ret_efail(Machine&, abi::x86::VmRegs&);
    uint32_t sh_get_desktop_folder(Machine&, abi::x86::VmRegs&);
    uint32_t sh_get_malloc(Machine&, abi::x86::VmRegs&);
    uint32_t sh_malloc_alloc(Machine&, abi::x86::VmRegs&);
    uint32_t sh_malloc_realloc(Machine&, abi::x86::VmRegs&);
    uint32_t sh_malloc_free(Machine&, abi::x86::VmRegs&);
    uint32_t sh_malloc_get_size(Machine&, abi::x86::VmRegs&);
    uint32_t sh_folder_enum(Machine&, abi::x86::VmRegs&);
    uint32_t sh_enum_next(Machine&, abi::x86::VmRegs&);
    uint32_t ole_co_create_instance(Machine&, abi::x86::VmRegs&);
    uint32_t sh_link_qi(Machine&, abi::x86::VmRegs&);
    uint32_t sh_persist_save(Machine&, abi::x86::VmRegs&);

    // advapi32
    uint32_t adv_reg_open_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_create_legacy_a(Machine&, abi::x86::VmRegs&);
    uint32_t reg_create(uint32_t hkey, uint32_t sub_va, uint32_t out_va, uint32_t disp_va);
    uint32_t adv_reg_create_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_query_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_set_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_close(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_flush(Machine&, abi::x86::VmRegs&);

    // user32
    uint32_t u32_register_class_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_register_class_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_create_window_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_destroy_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_show_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_update_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_peek_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_to_ascii(Machine&, abi::x86::VmRegs&);
    uint32_t u32_translate_message(Machine&, abi::x86::VmRegs&);
    uint32_t u32_dispatch_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_send_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_post_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_post_thread_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_post_quit_message(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_client_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_sys_color_brush(Machine&, abi::x86::VmRegs&);
    uint32_t _system_brushes[32]{};
    uint32_t u32_get_window_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_adjust_window_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_keyboard_type(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_system_metrics(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_async_key_state(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_cursor_pos(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_cursor_pos(Machine&, abi::x86::VmRegs&);
    void sync_pointer();
    void clamp_cursor();
    uint32_t u32_clip_cursor(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_cursor(Machine&, abi::x86::VmRegs&);
    uint32_t u32_show_cursor(Machine&, abi::x86::VmRegs&);
    uint32_t u32_dde_initialize(Machine&, abi::x86::VmRegs&);
    uint32_t u32_message_box_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_keyboard_state(Machine&, abi::x86::VmRegs&);
    uint32_t u32_vk_key_scan(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_keyboard_state(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_dc(Machine&, abi::x86::VmRegs&);
    uint32_t u32_release_dc(Machine&, abi::x86::VmRegs&);
    uint32_t u32_begin_paint(Machine&, abi::x86::VmRegs&);
    uint32_t u32_end_paint(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_capture(Machine&, abi::x86::VmRegs&);
    uint32_t u32_release_capture(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_capture(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_active_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_window_long_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_window_long_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_wsprintf_a(Machine&, abi::x86::VmRegs&);

    // gdi32
    uint32_t gdi_get_stock_object(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_compat_dc(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_delete_dc(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_dib_section(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_select_object(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_delete_object(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_bit_blt(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_device_caps(Machine&, abi::x86::VmRegs&);

    // winmm
    uint32_t mm_time_get_time(Machine&, abi::x86::VmRegs&);
    uint32_t mm_mci_send_command_a(Machine&, abi::x86::VmRegs&);

    // wsock32
    uint32_t ws_startup(Machine&, abi::x86::VmRegs&);
    uint32_t ws_unsupported(Machine&, abi::x86::VmRegs&);
    uint32_t ws_cleanup(Machine&, abi::x86::VmRegs&);
    uint32_t ws_get_last_error(Machine&, abi::x86::VmRegs&);
    uint32_t ws_socket(Machine&, abi::x86::VmRegs&);
    uint32_t ws_closesocket(Machine&, abi::x86::VmRegs&);
    uint32_t ws_bind(Machine&, abi::x86::VmRegs&);
    uint32_t ws_listen(Machine&, abi::x86::VmRegs&);
    uint32_t ws_accept(Machine&, abi::x86::VmRegs&);
    uint32_t ws_connect(Machine&, abi::x86::VmRegs&);
    uint32_t ws_send(Machine&, abi::x86::VmRegs&);
    uint32_t ws_recv(Machine&, abi::x86::VmRegs&);
    uint32_t ws_sendto(Machine&, abi::x86::VmRegs&);
    uint32_t ws_recvfrom(Machine&, abi::x86::VmRegs&);
    uint32_t ws_htons(Machine&, abi::x86::VmRegs&);
    uint32_t ws_htonl(Machine&, abi::x86::VmRegs&);
    uint32_t ws_inet_addr(Machine&, abi::x86::VmRegs&);
    uint32_t ws_select(Machine&, abi::x86::VmRegs&);
    uint32_t ws_ioctlsocket(Machine&, abi::x86::VmRegs&);
    uint32_t ws_setsockopt(Machine&, abi::x86::VmRegs&);
    uint32_t ws_getsockopt(Machine&, abi::x86::VmRegs&);
    uint32_t ws_getsockname(Machine&, abi::x86::VmRegs&);
    uint32_t ws_gethostname(Machine&, abi::x86::VmRegs&);
    uint32_t ws_wsa_async_select(Machine&, abi::x86::VmRegs&);
    uint32_t ws_wsa_async_gethostbyname(Machine&, abi::x86::VmRegs&);
    uint32_t ws_wsa_set_last_error(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_out_get_position(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_out_get_dev_caps_a(Machine&, abi::x86::VmRegs&);
    uint32_t mm_joy_get_pos(Machine&, abi::x86::VmRegs&);
    bool msg_matches_filter(const WinMsg& m, uint32_t filter_hwnd, uint32_t filter_min, uint32_t filter_max) const;
    void set_dsb_playing(DSoundBuffer& b, bool playing);

    // DirectDraw / DirectSound COM (win_dx.cc)
    uint32_t dx_ddraw_create(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddraw_create_ex(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddraw_enum_a(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddraw_enum_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dinput_create_a(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dinput_create_ex(Machine&, abi::x86::VmRegs&);
    uint32_t dx_di_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_di_create_device(Machine&, abi::x86::VmRegs&);
    uint32_t dx_di_create_device_ex(Machine&, abi::x86::VmRegs&);
    uint32_t di_make_device(uint32_t rguid, uint32_t pp_dev);
    uint32_t dx_did_enum_objects(Machine&, abi::x86::VmRegs&);
    void enum_input_next(abi::x86::VmRegs&, uint32_t, uint32_t, uint32_t, bool, uint32_t, uint32_t);
    uint32_t dx_di_enum_devices(Machine&, abi::x86::VmRegs&);
    uint32_t dx_did_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_did_get_caps(Machine&, abi::x86::VmRegs&);
    uint32_t dx_did_get_state(Machine&, abi::x86::VmRegs&);
    uint32_t dx_read_device_data(Machine&, abi::x86::VmRegs&);
    uint32_t dx_did_get_data(Machine&, abi::x86::VmRegs&);
    uint32_t dx_did_get_info(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_query_interface(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_addref(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_create_clipper(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_create_palette(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_create_surface(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_enum_display_modes(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_get_caps(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_get_display_mode(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_restore_display_mode(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_set_coop_level(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_set_display_mode(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_wait_vblank(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd2_get_avail_vid_mem(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dd_get_device_identifier(Machine&, abi::x86::VmRegs&);
    uint32_t dx_d3d7_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_d3d7_enum_devices(Machine&, abi::x86::VmRegs&);
    uint32_t dx_d3d7_enum_zbuffer(Machine&, abi::x86::VmRegs&);
    uint32_t dx_d3d7_create_device(Machine&, abi::x86::VmRegs&);
    uint32_t dx_d3d7_create_vb(Machine&, abi::x86::VmRegs&);
    // IDirect3DDevice7 COM methods (win_d3d.cc)
    uint32_t d3d_dev_release(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_caps(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_enum_tex_formats(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_begin_scene(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_end_scene(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_d3d(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_rt(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_rt(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_clear(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_transform(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_transform(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_mul_transform(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_viewport(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_viewport(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_material(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_material(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_light(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_light(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_light_enable(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_light_enable(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_rs(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_rs(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_texture(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_texture(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_tss(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_tss(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_validate(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_load(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_draw_prim(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_draw_indexed_prim(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_draw_prim_strided(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_draw_indexed_prim_strided(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_draw_prim_vb(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_draw_indexed_prim_vb(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_set_clip_plane(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_get_clip_plane(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_create_sb(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_dev_end_sb(Machine&, abi::x86::VmRegs&);
    // IDirect3DVertexBuffer7 COM methods (win_d3d.cc)
    uint32_t d3d_vb_release(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_vb_lock(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_vb_unlock(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_vb_process_vertices(Machine&, abi::x86::VmRegs&);
    uint32_t d3d_vb_get_desc(Machine&, abi::x86::VmRegs&);
    // OpenGL / WGL / GLU handlers (win_gl.cc)
    uint32_t gdi_choose_pixel_format(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_pixel_format(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_describe_pixel_format(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_swap_buffers(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_create_context(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_delete_context(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_make_current(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_get_current_context(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_get_current_dc(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_get_proc_address(Machine&, abi::x86::VmRegs&);
    uint32_t wgl_get_extensions_string(Machine&, abi::x86::VmRegs&);
    uint32_t gl_get_error(Machine&, abi::x86::VmRegs&);
    uint32_t gl_get_string(Machine&, abi::x86::VmRegs&);
    uint32_t gl_enable(Machine&, abi::x86::VmRegs&);
    uint32_t gl_disable(Machine&, abi::x86::VmRegs&);
    uint32_t gl_is_enabled(Machine&, abi::x86::VmRegs&);
    uint32_t gl_get_booleanv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_get_integerv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_get_floatv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_get_doublev(Machine&, abi::x86::VmRegs&);
    uint32_t gl_push_attrib(Machine&, abi::x86::VmRegs&);
    uint32_t gl_pop_attrib(Machine&, abi::x86::VmRegs&);
    uint32_t gl_finish(Machine&, abi::x86::VmRegs&);
    uint32_t gl_flush(Machine&, abi::x86::VmRegs&);
    uint32_t gl_hint(Machine&, abi::x86::VmRegs&);
    uint32_t gl_viewport(Machine&, abi::x86::VmRegs&);
    uint32_t gl_depth_range(Machine&, abi::x86::VmRegs&);
    uint32_t gl_scissor(Machine&, abi::x86::VmRegs&);
    uint32_t gl_clear_color(Machine&, abi::x86::VmRegs&);
    uint32_t gl_clear_depth(Machine&, abi::x86::VmRegs&);
    uint32_t gl_clear_stencil(Machine&, abi::x86::VmRegs&);
    uint32_t gl_clear(Machine&, abi::x86::VmRegs&);
    uint32_t gl_depth_func(Machine&, abi::x86::VmRegs&);
    uint32_t gl_depth_mask(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color_mask(Machine&, abi::x86::VmRegs&);
    uint32_t gl_blend_func(Machine&, abi::x86::VmRegs&);
    uint32_t gl_alpha_func(Machine&, abi::x86::VmRegs&);
    uint32_t gl_stencil_func(Machine&, abi::x86::VmRegs&);
    uint32_t gl_stencil_op(Machine&, abi::x86::VmRegs&);
    uint32_t gl_stencil_mask(Machine&, abi::x86::VmRegs&);
    uint32_t gl_cull_face(Machine&, abi::x86::VmRegs&);
    uint32_t gl_front_face(Machine&, abi::x86::VmRegs&);
    uint32_t gl_polygon_mode(Machine&, abi::x86::VmRegs&);
    uint32_t gl_polygon_offset(Machine&, abi::x86::VmRegs&);
    uint32_t gl_shade_model(Machine&, abi::x86::VmRegs&);
    uint32_t gl_line_width(Machine&, abi::x86::VmRegs&);
    uint32_t gl_point_size(Machine&, abi::x86::VmRegs&);
    uint32_t gl_draw_buffer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_read_buffer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_clip_plane(Machine&, abi::x86::VmRegs&);
    uint32_t gl_fogi(Machine&, abi::x86::VmRegs&);
    uint32_t gl_fogf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_fogfv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_fogiv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_matrix_mode(Machine&, abi::x86::VmRegs&);
    uint32_t gl_load_identity(Machine&, abi::x86::VmRegs&);
    uint32_t gl_load_matrixf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_load_matrixd(Machine&, abi::x86::VmRegs&);
    uint32_t gl_mult_matrixf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_mult_matrixd(Machine&, abi::x86::VmRegs&);
    uint32_t gl_push_matrix(Machine&, abi::x86::VmRegs&);
    uint32_t gl_pop_matrix(Machine&, abi::x86::VmRegs&);
    uint32_t gl_translatef(Machine&, abi::x86::VmRegs&);
    uint32_t gl_translated(Machine&, abi::x86::VmRegs&);
    uint32_t gl_rotatef(Machine&, abi::x86::VmRegs&);
    uint32_t gl_rotated(Machine&, abi::x86::VmRegs&);
    uint32_t gl_scalef(Machine&, abi::x86::VmRegs&);
    uint32_t gl_scaled(Machine&, abi::x86::VmRegs&);
    uint32_t gl_ortho(Machine&, abi::x86::VmRegs&);
    uint32_t gl_frustum(Machine&, abi::x86::VmRegs&);
    uint32_t gl_begin(Machine&, abi::x86::VmRegs&);
    uint32_t gl_end(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex2f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex2i(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex2d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex2fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex3f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex3i(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex3d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex3fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex3dv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex4f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex4fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color3f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color3ub(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color3fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color3ubv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color4f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color4ub(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color4fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color4ubv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_normal3f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_normal3fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_normal3d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_texcoord1f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_texcoord2f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_texcoord2d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_texcoord2fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_texcoord2dv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_multitexcoord2f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_multitexcoord2fv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_rectf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_enable_client_state(Machine&, abi::x86::VmRegs&);
    uint32_t gl_disable_client_state(Machine&, abi::x86::VmRegs&);
    uint32_t gl_vertex_pointer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color_pointer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_normal_pointer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_texcoord_pointer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_draw_arrays(Machine&, abi::x86::VmRegs&);
    uint32_t gl_draw_elements(Machine&, abi::x86::VmRegs&);
    uint32_t gl_array_element(Machine&, abi::x86::VmRegs&);
    uint32_t gl_lock_arrays_ext(Machine&, abi::x86::VmRegs&);
    uint32_t gl_unlock_arrays_ext(Machine&, abi::x86::VmRegs&);
    uint32_t gl_gen_buffers(Machine&, abi::x86::VmRegs&);
    uint32_t gl_delete_buffers(Machine&, abi::x86::VmRegs&);
    uint32_t gl_bind_buffer(Machine&, abi::x86::VmRegs&);
    uint32_t gl_buffer_data(Machine&, abi::x86::VmRegs&);
    uint32_t gl_buffer_sub_data(Machine&, abi::x86::VmRegs&);
    uint32_t gl_lightf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_lighti(Machine&, abi::x86::VmRegs&);
    uint32_t gl_lightfv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_light_modelf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_light_modeli(Machine&, abi::x86::VmRegs&);
    uint32_t gl_light_modelfv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_materialf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_materiali(Machine&, abi::x86::VmRegs&);
    uint32_t gl_materialfv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_color_material(Machine&, abi::x86::VmRegs&);
    uint32_t gl_gen_textures(Machine&, abi::x86::VmRegs&);
    uint32_t gl_delete_textures(Machine&, abi::x86::VmRegs&);
    uint32_t gl_bind_texture(Machine&, abi::x86::VmRegs&);
    uint32_t gl_is_texture(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_image_2d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_sub_image_2d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_copy_tex_image_2d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_copy_tex_sub_image_2d(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_parameteri(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_parameterf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_parameterfv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_envi(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_envf(Machine&, abi::x86::VmRegs&);
    uint32_t gl_tex_envfv(Machine&, abi::x86::VmRegs&);
    uint32_t gl_pixel_storei(Machine&, abi::x86::VmRegs&);
    uint32_t gl_active_texture(Machine&, abi::x86::VmRegs&);
    uint32_t gl_client_active_texture(Machine&, abi::x86::VmRegs&);
    uint32_t gl_read_pixels(Machine&, abi::x86::VmRegs&);
    uint32_t gl_draw_pixels(Machine&, abi::x86::VmRegs&);
    uint32_t gl_raster_pos2i(Machine&, abi::x86::VmRegs&);
    uint32_t gl_raster_pos2f(Machine&, abi::x86::VmRegs&);
    uint32_t gl_gen_lists(Machine&, abi::x86::VmRegs&);
    uint32_t gl_delete_lists(Machine&, abi::x86::VmRegs&);
    uint32_t gl_new_list(Machine&, abi::x86::VmRegs&);
    uint32_t gl_end_list(Machine&, abi::x86::VmRegs&);
    uint32_t gl_call_list(Machine&, abi::x86::VmRegs&);
    uint32_t gl_call_lists(Machine&, abi::x86::VmRegs&);
    uint32_t gl_list_base(Machine&, abi::x86::VmRegs&);
    uint32_t glu_perspective(Machine&, abi::x86::VmRegs&);
    uint32_t glu_look_at(Machine&, abi::x86::VmRegs&);
    uint32_t glu_ortho2d(Machine&, abi::x86::VmRegs&);
    uint32_t glu_build_2d_mipmaps(Machine&, abi::x86::VmRegs&);
    uint32_t glu_error_string(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_addref(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_blt(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_blt_fast(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_flip(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_get_attached(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_get_caps(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_get_dc(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_release_dc(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_get_desc(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_get_palette(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_get_pixel_format(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_is_lost(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_lock(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_unlock(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_restore(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_set_clipper(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_set_color_key(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dds_set_palette(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddp_addref(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddp_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddp_get_entries(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddp_set_entries(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddc_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ddc_set_hwnd(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsound_create(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ds_release(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ds_create_buf(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ds_dup_buf(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ds_get_caps(Machine&, abi::x86::VmRegs&);
    uint32_t dx_ds_set_coop(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_addref(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_release(Machine&, abi::x86::VmRegs&);
    template<unsigned Offset, unsigned Count, bool Set>
    uint32_t dx_spatial(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_get_freq(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_get_caps(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_get_pos(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_get_format(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_set_format(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_get_status(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_lock(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_play(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_set_pos(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_set_vol(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_set_pan(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_set_freq(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_stop(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_unlock(Machine&, abi::x86::VmRegs&);
    uint32_t dx_dsb_restore(Machine&, abi::x86::VmRegs&);

    uint32_t com_object_handle(uint32_t this_va) const;

    // Extended Win9x/StarCraft compatibility handlers (win_compat.cc)
    uint32_t crt_malloc(Machine&, abi::x86::VmRegs&);
    uint32_t crt_calloc(Machine&, abi::x86::VmRegs&);
    uint32_t crt_realloc(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strupr(Machine&, abi::x86::VmRegs&);
    uint32_t crt_stricmp(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strnicmp(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strncmp(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strpbrk(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strstr(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strtol(Machine&, abi::x86::VmRegs&);
    uint32_t crt_strtoul(Machine&, abi::x86::VmRegs&);
    uint32_t crt_toupper(Machine&, abi::x86::VmRegs&);
    uint32_t crt_wcslen(Machine&, abi::x86::VmRegs&);
    uint32_t crt_wcstombs(Machine&, abi::x86::VmRegs&);
    uint32_t crt_fullpath(Machine&, abi::x86::VmRegs&);
    uint32_t crt_vsprintf(Machine&, abi::x86::VmRegs&);
    uint32_t k32_set_handle_count(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrcpyn_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_set_end_of_file(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_temp_path_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_temp_filename_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_logical_drives_str_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_mul_div(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_env_strings_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_find_resource_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_load_resource(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lock_resource(Machine&, abi::x86::VmRegs&);
    uint32_t k32_sizeof_resource(Machine&, abi::x86::VmRegs&);
    uint32_t k32_compare_string_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_compare_string_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lcmap_string_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lcmap_string_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_string_type_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_string_type_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_locale_info_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_locale_info_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_tz_info(Machine&, abi::x86::VmRegs&);
    uint32_t k32_ft_to_local_ft(Machine&, abi::x86::VmRegs&);
    uint32_t k32_ft_to_systime(Machine&, abi::x86::VmRegs&);
    uint32_t k32_systime_to_ft(Machine&, abi::x86::VmRegs&);
    uint32_t k32_compare_ft(Machine&, abi::x86::VmRegs&);
    uint32_t k32_format_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_profile_int_a(Machine&, abi::x86::VmRegs&);
    std::string profile_value(uint32_t section, uint32_t key, uint32_t file, std::string result = {});
    uint32_t k32_get_profile_string_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_system_lang_id(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_exit_code_thread(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_clip_cursor(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_rect_empty(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_private_profile_int_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_private_profile_str_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_computer_name_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_duplicate_handle(Machine&, abi::x86::VmRegs&);
    uint32_t k32_terminate_thread(Machine&, abi::x86::VmRegs&);
    uint32_t u32_msg_wait_for_multiple(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_current_pos_ex(Machine&, abi::x86::VmRegs&);
    uint32_t ws_getpeername(Machine&, abi::x86::VmRegs&);
    uint32_t ws_inet_ntoa(Machine&, abi::x86::VmRegs&);
    uint32_t ws_gethostbyname(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_thread(Machine&, abi::x86::VmRegs&);
    uint32_t k32_exit_thread(Machine&, abi::x86::VmRegs&);
    uint32_t k32_resume_thread(Machine&, abi::x86::VmRegs&);
    uint32_t k32_suspend_thread(Machine&, abi::x86::VmRegs&);
    uint32_t k32_open_event_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_wait_multiple(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_full_path_name_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_short_path_name_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_windows_dir_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_system_dir_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_move_file_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_remove_dir_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_semaphore_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_release_semaphore(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_env_var_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_global_handle(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_logical_drives(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_file_time(Machine&, abi::x86::VmRegs&);
    uint32_t k32_ft_to_dos_datetime(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_key_name_text_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_map_virtual_key_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_message_box_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_char_lower_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_char_upper_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_load_image_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_create_process_a(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_exit_code_process(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrcmp_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_get_user_name_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_open_legacy_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_delete_value_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_delete_key_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_enum_key_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_enum_value_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_query_info_key_a(Machine&, abi::x86::VmRegs&);
    uint32_t adv_open_process_token(Machine&, abi::x86::VmRegs&);
    uint32_t u32_wvsprintf_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_wait_message(Machine&, abi::x86::VmRegs&);
    uint32_t u32_dialog_box_param_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_create_dialog_param_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_end_dialog(Machine&, abi::x86::VmRegs&);
    uint32_t u32_def_dlg_proc_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_is_dialog_message_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_focus(Machine&, abi::x86::VmRegs&);
    uint32_t def_wndproc_dispatch(abi::x86::VmRegs& regs, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
    void queue_paint_tree(uint32_t hwnd);
    uint32_t u32_get_dlg_item(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_dlg_ctrl_id(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_dlg_item_text_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_dlg_item_text_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_send_dlg_item_msg_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_dib_color_table(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_dib_color_table(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_rect_rgn_indirect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_fill_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_windows_hook_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_unhook_windows_hook_ex(Machine&, abi::x86::VmRegs&);
    uint32_t u32_create_menu(Machine&, abi::x86::VmRegs&);
    uint32_t u32_redraw_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_move_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_change_display_settings_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_dc_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_shape(abi::x86::VmRegs&, bool);
    uint32_t gdi_rectangle(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_ellipse(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_text_align(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_brush(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_pen(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_move_to_ex(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_line_to(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_map_mode(Machine&, abi::x86::VmRegs&);
    uint32_t k32_get_atom_name_a(Machine&, abi::x86::VmRegs&);
    uint32_t mm_open_source(Machine&, abi::x86::VmRegs&);
    uint32_t mm_time_get_dev_caps(Machine&, abi::x86::VmRegs&);
    uint32_t mm_time_set_event(Machine&, abi::x86::VmRegs&);
    uint32_t mm_time_kill_event(Machine&, abi::x86::VmRegs&);
    uint32_t mm_joy_get_dev_caps_a(Machine&, abi::x86::VmRegs&);
    uint32_t ws_open_printer_a(Machine&, abi::x86::VmRegs&);
    uint32_t ws_enum_printers_a(Machine&, abi::x86::VmRegs&);
    uint32_t ws_doc_properties_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_palette_entries(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_palette_entries(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_stretch_blt(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_stretch_dibits(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_dibits_to_device(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_nearest_palette_index(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_pat_blt(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_text_color(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_bk_color(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_bk_mode(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_text_out_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_ext_text_out_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_draw_text_a(Machine&, abi::x86::VmRegs&);
    uint32_t sh_shell_execute_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_load_string_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_call_wndproc_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_prop_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_prop_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_remove_prop_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_find_window_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_window_text_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_window_text_len_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_window_text_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_is_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_is_window_visible(Machine&, abi::x86::VmRegs&);
    uint32_t u32_is_window_enabled(Machine&, abi::x86::VmRegs&);
    uint32_t u32_enable_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_is_child(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_parent(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_desktop_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_top_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_window_pos(Machine&, abi::x86::VmRegs&);
    uint32_t u32_client_to_screen(Machine&, abi::x86::VmRegs&);
    uint32_t u32_map_window_points(Machine&, abi::x86::VmRegs&);
    uint32_t u32_screen_to_client(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_active_window(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_class_info_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_class_info_ex_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_class_name_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_window_thread_pid(Machine&, abi::x86::VmRegs&);
    uint32_t u32_inflate_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_equal_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_copy_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_offset_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_pt_in_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_intersect_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_client_screen(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_sys_color(Machine&, abi::x86::VmRegs&);
    uint32_t u32_set_timer(Machine&, abi::x86::VmRegs&);
    uint32_t u32_kill_timer(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_focus(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_palette(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_select_palette(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_realize_palette(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_rect_rgn(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_combine_rgn(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_rect_in_region(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_region_data(Machine&, abi::x86::VmRegs&);
    uint32_t u32_get_update_rgn(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_text_extent_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_text_metrics_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_object_a(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_font(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_bitmap(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_pattern_brush(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_compat_bitmap(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_create_di_bitmap(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_pixel(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_pixel(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_rop2(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_set_brush_org_ex(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_dc_org_ex(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_text_out_w(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_get_text_metrics_w(Machine&, abi::x86::VmRegs&);
    uint32_t gdi_line_dda(Machine&, abi::x86::VmRegs&);
    uint32_t u32_load_bitmap_a(Machine&, abi::x86::VmRegs&);
    uint32_t u32_load_image_w(Machine&, abi::x86::VmRegs&);
    std::string resolve_class_name(uint32_t cls_arg, bool wide) const;
    uint32_t u32_register_class_common(abi::x86::VmRegs&, bool ex, bool wide);
    uint32_t u32_register_class_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_register_class_ex_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_create_window_ex_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_create_window_common(abi::x86::VmRegs&, bool wide);
    uint32_t u32_load_string_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_draw_text_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_draw_text_common(abi::x86::VmRegs&, bool wide);
    uint32_t u32_invert_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_frame_rect(Machine&, abi::x86::VmRegs&);
    uint32_t u32_message_box_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_message_box_common(abi::x86::VmRegs&, bool wide);
    uint32_t u32_dialog_box_param_w(Machine&, abi::x86::VmRegs&);
    uint32_t u32_dialog_box_common(abi::x86::VmRegs&, bool wide);
    uint32_t u32_check_dlg_button(Machine&, abi::x86::VmRegs&);
    uint32_t u32_is_dlg_button_checked(Machine&, abi::x86::VmRegs&);
    uint32_t u32_check_radio_button(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_create_w(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_query_w(Machine&, abi::x86::VmRegs&);
    uint32_t adv_reg_set_w(Machine&, abi::x86::VmRegs&);
    uint32_t k32_lstrlen_w(Machine&, abi::x86::VmRegs&);
    uint32_t crt_controlfp(Machine&, abi::x86::VmRegs&);
    uint32_t crt_p_fmode(Machine&, abi::x86::VmRegs&);
    uint32_t crt_p_commode(Machine&, abi::x86::VmRegs&);
    uint32_t crt_getmainargs(Machine&, abi::x86::VmRegs&);
    uint32_t crt_srand(Machine&, abi::x86::VmRegs&);
    uint32_t crt_rand(Machine&, abi::x86::VmRegs&);
    uint32_t crt_time(Machine&, abi::x86::VmRegs&);
    uint32_t crt_exit(Machine&, abi::x86::VmRegs&);

    Vm& _vm;
    Console& _console;
    uint8_t* _base = nullptr;
    uint64_t _arena_size = 0;
    int _exit_code = 0;
    uint32_t _last_error = 0;
    uint32_t _wsa_error = 0;
    uint64_t _start_ns = 0;

    std::string _exe_dir;
    std::string _exe_path;
    std::string _cwd;
    std::string _win_cwd = "C:\\";
    char _cur_drive = 'C';
    int _exe_dir_fd = -1;
    struct DriveMap {
        std::string host_dir;
        int dir_fd = -1;
        bool cdrom = false;
        bool read_only = false;
    };
    DriveMap _drives[26]{};
    struct Win16Seg {
        uint16_t sel = 0;
        uint32_t base = 0;
        uint32_t limit = 0;
        uint16_t attrib = 0;
        bool global = false;
        uint16_t locks = 0;
    };
    bool win16_load_segments(const std::vector<uint8_t>& img, uint32_t ne, std::vector<uint16_t>& sels,
                             std::vector<uint32_t>& vas, std::vector<uint32_t>& ends);
    bool win16_load_exports(const std::vector<uint8_t>& img, uint32_t ne, uint16_t module);
    std::unordered_map<std::string, uint32_t> _win16_exports;
    std::vector<uint16_t> _win16_activation_order;
    void win16_resources(const std::vector<uint8_t>& img, uint32_t ne, uint16_t module);
    std::unordered_map<std::string, uint16_t> _win16_libraries;
    struct Win16Rsrc {
        uint16_t module = 0;
        std::string type_str;
        uint16_t type_id = 0;
        uint16_t name_id = 0;
        std::string name_str;
        uint32_t va = 0;
        uint32_t size = 0;
        uint16_t sel = 0;
    };
    struct Win16CbFrame {
        bool mm_timer = false;
        uint16_t destroy_hwnd = 0;
        abi::x86::VmSeg saved_cs{}, saved_ss{}, saved_ds{}, saved_es{};
        uint32_t saved_rip = 0, saved_rsp = 0;
        uint32_t saved_rax = 0, saved_rdx = 0;
        bool preserve_ret = false;
    };
    struct Win16Thunk {
        std::string mod;
        uint16_t ord = 0;
        uint16_t arg_bytes = 0;
        bool is_cdecl = false;
    };
    bool start_win16(Machine& machine, const char* path, int argc, char* const* argv);
    uint16_t win16_alloc_seg(uint32_t base, uint32_t limit, bool code);
    bool win16_lookup_seg(uint16_t sel, abi::x86::VmSeg& out) const;
    uint16_t win16_emit_thunk(const std::string& mod, uint16_t ord, uint16_t arg_bytes, bool is_cdecl);
    void win16_invoke_wndproc(abi::x86::VmRegs& regs, uint32_t farproc, uint16_t hwnd, uint16_t msg, uint16_t wp, uint32_t lp, bool preserve_ret = false, const MmTimer* timer = nullptr);
    bool win16_callback_return(Machine& machine, abi::x86::VmRegs& regs);
    bool win16_dispatch(Machine& machine, abi::x86::VmRegs& regs, uint32_t w16_id);

    bool _win16 = false;
    uint16_t _win16_width = 640, _win16_height = 480;
    uint16_t _win16_next_slot = 8u;
    uint32_t _win16_gdt_va = 0;
    uint32_t _win16_dos_files[256]{};
    uint16_t _win16_thunk_sel = 0;
    uint32_t _win16_thunk_va = 0;
    uint16_t _win16_dgroup_sel = 0;
    uint32_t _win16_dgroup_va = 0;
    uint16_t _win16_psp_sel = 0;
    uint16_t _win16_stack_sz = 0x2000u;
    uint32_t _win16_def_wndproc = 0;
    uint16_t _win16_capture_hwnd = 0;
    std::vector<Win16Seg> _win16_segs;
    std::vector<Win16Rsrc> _win16_rsrcs;
    std::vector<Win16Thunk> _win16_thunks;
    std::vector<Win16CbFrame> _win16_cb_frames;
    std::unordered_map<std::string, uint16_t> _win16_thunk_off;
    std::unordered_map<std::string, std::string> _win16_ini;

    uint32_t _cmdline_va = 0;
    uint32_t _crt_rand_seed = 1u;
    uint32_t _crt_fmode_va = 0;
    uint32_t _crt_commode_va = 0;
    uint32_t _crt_acmdln_va = 0;
    uint32_t _crt_adjust_fdiv_va = 0;
    uint32_t _env_va = 0;
    uint32_t _env_w_va = 0;
    uint32_t _main_hmodule = 0;
    uint32_t _temp_seq = 1;
    std::unordered_map<uint32_t, std::unordered_map<std::string, uint32_t>> _wnd_props;
    size_t _wnd_props_count = 0;

    // Thunk & COM vtable bump allocators
    enum class TrapMode : uint8_t { kInt80 = 0, kVmcall, kVmmcall };
    TrapMode _trap_mode = TrapMode::kInt80;
    bool _hw_user32 = false;
    bool _hw_vmx_svm = false;
    uint8_t _tsc_shift = 0;
    uint32_t guest_tsc_khz(uint32_t khz) const override { return khz >> _tsc_shift; }
    uint16_t _cs_sel = kCsSel;
    uint16_t _ds_sel = kDsSel;
    uint16_t _fs_sel = kFsSel;
    uint16_t _fs_attrib = 0x0C93u;
    uint16_t alloc_teb_selector(uint32_t teb_va);
    uint8_t emit_trap_bytes(uint8_t* p) const;

    uint32_t _next_thunk_va = kThunkBaseVa;
    uint32_t _next_com_va = kComVtableVa;
    uint32_t _cb_ret_stub_va = 0;
    uint32_t _thread_exit_stub_va = 0;
    uint32_t _dlg_loop_stub_va = 0;
    uint32_t _def_wndproc_va = 0;
    uint32_t _def_dlg_proc_va = 0;
    uint32_t _inet_ntoa_va = 0;
    uint32_t _tls_alloc_id = ~0u;
    uint32_t _tls_free_id = ~0u;
    std::vector<ThunkEntry> _thunks;
    std::unordered_map<std::string, uint32_t> _api_by_name; // "dll!func" -> stub_va
    std::unordered_map<std::string, uint32_t> _api_by_ord;  // "dll@#ord" -> stub_va
    std::vector<CallbackFrame> _cb_frames;
    std::vector<GuestThread> _threads;
    size_t _cur_thread = 0;
    uint64_t _semaphore_order = 0;
    uint32_t _next_tid = 1002u;
    uint32_t _api_slice_ticks = 0;
    std::vector<DialogState> _dlg_stack;
    uint32_t _gdi_palette[256]{};
    bool _gdi_palette_realized = false;

    // Virtual & heap allocators
    uint32_t _next_dll_va = kDllRegionVa;
    uint32_t _next_vm_va = kHeapRegionVa;
    std::vector<VmBlock> _vm_blocks;
    std::vector<HeapNode> _heap_nodes;
    std::vector<uint32_t> _heap_free_nodes;
    uint32_t _heap_bins[kHeapBins]{};
    uint32_t _heap_bin_mask = 0;
    std::unordered_map<uint32_t, uint32_t> _heap_by_va;
    std::vector<MappedView> _mapped_views;

    // Modules, TLS, handles, registry
    std::vector<Module> _modules;
    std::vector<bool> _tls_used;
    std::vector<uint32_t> _tls_vals;
    std::vector<HandleObj> _handles; // index 0 unused; handle = (idx << 2) + 0x100
    std::vector<uint32_t> _free_handles;
    std::unordered_map<std::string, std::unordered_map<std::string, RegValue>> _registry;
    size_t _registry_bytes = 0;
    bool _registry_dirty = false;

    // Windowing, input & messages
    bool _allow_window = true;
    bool _allow_sound = true;
    uint8_t _trace = 0;
    std::unique_ptr<Window> _window;
    abi::IoRing _audio_ring{};
    struct WaveBlock { uint32_t header, addr, frames; };
    std::vector<WaveBlock> _wave_queue;
    uint32_t _wave_rate = 0, _wave_channels = 0, _wave_bytes = 0;
    uint64_t _wave_pos = 0;
    bool _wave_paused = false;
    bool mixer_active() const { return _dsb_playing_count || (!_wave_paused && !_wave_queue.empty()); }
    void wave_done();
    void mix_wave(int32_t*, uint32_t);
    uint32_t mm_wave_open(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_close(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_prepare(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_unprepare(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_write(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_reset(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_pause(Machine&, abi::x86::VmRegs&);
    uint32_t mm_wave_restart(Machine&, abi::x86::VmRegs&);
    Mutex _dsound_mutex{};
    Event _dsound_wake{};
    Thread _dsound_thread{};
    bool _dsound_started = false;
    bool _dsound_quit = false;
    std::unique_ptr<SoundOut> _sound;
    bool _sound_started = false;
    uint64_t _last_audio_ns = 0;
    uint64_t _dsound_rest = 0;
    uint64_t _last_pump_us = 0;
    Picture _pic{};
    bool _dd_pic_valid = false;
    std::unordered_map<std::string, WinClass> _classes;
    std::unordered_map<uint16_t, std::string> _class_atoms;
    uint16_t _next_class_atom = 0xC001u;
    std::deque<WinMsg> _msg_queue;
    std::vector<WinTimer> _timers;
    uint32_t _next_timer_id = 1;
    std::vector<MmTimer> _mm_timers;
    uint32_t _next_mm_timer_id = 1;
    bool _in_mm_timer = false;
    X87 _mm_timer_saved_x87{};
    JitState::Sse _mm_timer_saved_sse{};
    uint32_t _last_key_vk = 0;
    uint32_t _last_key_ch = 0;
    uint32_t _kbd_hook_va = 0;
    void wnd_screen_origin(uint32_t hwnd, int32_t& ox, int32_t& oy) const;
    uint32_t _main_hwnd = 0;
    uint32_t _active_hwnd = 0;
    uint32_t _focus_hwnd = 0;
    uint32_t _capture_hwnd = 0;
    uint32_t _desktop_hwnd = 0;
    uint32_t _paint_depth = 0;
    uint32_t _paint_dirty_y0 = ~0u, _paint_dirty_y1 = 0u;
    bool _paint_dirty_full = false;
    uint32_t _createstruct_pool_va = 0;
    uint32_t _createstruct_slot = 0;
    int32_t _cursor_x = 320, _cursor_y = 240;
    int32_t _host_x = -1, _host_y = -1;
    int32_t _cursor_count = 0;
    uint32_t _cursor_handle = 1;
    bool _cursor_clipped = false;
    int32_t _clip_left = 0, _clip_top = 0, _clip_right = 0, _clip_bottom = 0;
    bool _cursor_warped = false;
    bool _absolute_mouse = false;
    struct MouseRecord { uint32_t offset, value, time; };
    static constexpr uint32_t kMouseQueue = 128;
    MouseRecord _mouse_records[kMouseQueue]{};
    uint32_t _mouse_sequence = 0;
    uint8_t _key_state[256]{};
    struct KeyRecord { uint32_t offset, value, time; };
    static constexpr uint32_t kInputQueue = 128;
    KeyRecord _key_records[kInputQueue]{};
    uint32_t _key_sequence = 0;
    uint8_t _dik_state[256]{};
    bool _quit_posted = false;
    uint32_t _quit_code = 0;
    uint32_t _empty_peeks = 0;
    void sleep_pumped(uint32_t ms);

    // DirectDraw, DirectSound & DirectInput COM vtable VAs
    uint32_t _vt_ddraw = 0, _vt_ddraw2 = 0, _vt_ddraw7 = 0, _vt_ddsurface = 0, _vt_ddpalette = 0, _vt_ddclipper = 0;
    uint32_t _vt_d3d1 = 0;
    uint32_t _vt_dev1 = 0;
    uint32_t _vt_view1 = 0;
    uint32_t _vt_buf1 = 0;
    uint32_t _vt_tex1 = 0;
    uint32_t legacy_buffer(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_caps(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_clear(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_enum(Machine&, abi::x86::VmRegs&);
    void legacy_clear_depth();
    void legacy_triangle(uint32_t a, uint32_t b, uint32_t c);
    uint32_t legacy_execute(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_get_data(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_lock(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_release(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_set_data(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_set_view(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_tex_handle(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_tex_load(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_viewport(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_device(uint32_t surface, uint32_t dst);
    uint32_t legacy_object(uint32_t vt, uint32_t dst, uint32_t size);
    uint32_t create_d3d_device(uint32_t d3d, uint32_t rt, uint32_t dst, uint32_t vt);
    uint32_t set_render_state(uint32_t state, uint32_t val);
    uint32_t set_texture(uint32_t stage, uint32_t th);
    uint32_t _legacy_desc = 0;
    uint32_t ensure_legacy_desc();
    uint32_t _vt_d3d7 = 0, _vt_d3ddev7 = 0, _vt_d3dvb7 = 0;
    uint32_t _vt_dsound = 0, _vt_dsbuffer = 0, _vt_listener = 0, _vt_source = 0;
    uint32_t _vt_dinput = 0, _vt_didevice = 0;
    uint32_t _vt_d3d3 = 0, _vt_dev3 = 0;
    uint32_t _vt_d3d2 = 0, _vt_dev2 = 0, _vt_tex2 = 0;
    uint32_t legacy_create2(Machine&, abi::x86::VmRegs&);
    uint32_t _vt_mat1 = 0, _vt_mat2 = 0;
    uint32_t legacy_material(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_set_material(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_get_material(Machine&, abi::x86::VmRegs&);
    uint32_t legacy_view_clear(Machine&, abi::x86::VmRegs&);
    uint32_t _dd_enum_va = 0;
    uint32_t _dd_enum_str_va = 0;
    uint32_t _d3d_enum_va = 0;
    // Hardware OpenGL (libGL) & Direct3D7->libGL bridge state
    bool _gl_active = false;
    bool _gl_has_hw3d = false;
    uint32_t _gl_width = 0, _gl_height = 0;
    uint32_t _gl_current_hglrc = 0, _gl_current_hdc = 0;
    uint32_t _gl_2d_tex = 0, _gl_2d_tex_w = 0, _gl_2d_tex_h = 0;
    uint32_t _gl_bound_vbo = 0, _gl_bound_ibo = 0;
    uint32_t _gl_pack_align = 4, _gl_pack_row_len = 0, _gl_pack_skip_rows = 0, _gl_pack_skip_pixels = 0;
    uint32_t _gl_unpack_align = 4, _gl_unpack_row_len = 0, _gl_unpack_skip_rows = 0, _gl_unpack_skip_pixels = 0;
    uint32_t _gl_array_enabled = 0;
    uint32_t _gl_client_tex_unit = 0;
    uint32_t _gl_tex_array_enabled = 0;
    struct GlArrayState { uint32_t va = 0, size = 0, type = 0, stride = 0; bool vbo = false; };
    GlArrayState _gl_arrays[4]{};
    GlArrayState _gl_tex_arrays[8]{};
    std::vector<uint32_t> _gl_2d_rgba;
    std::vector<uint8_t> _d3d_tex_scratch;
    std::string _gl_title = "vrtl Win32";
    std::unordered_map<uint32_t, uint32_t> _gl_string_cache;
    uint32_t _wgl_ext_va = 0;
    // Active Direct3D7 device state
    uint32_t _d3d_active_dev = 0;
    uint32_t _d3d_rt_handle = 0;
    bool _d3d_in_scene = false;
    bool _d3d_scene_rendered = false;
    struct D3dOverlay {
        uint32_t src_h = 0;
        int32_t dx = 0, dy = 0, dw = 0, dh = 0;
        int32_t sx = 0, sy = 0, sw = 0, sh = 0;
        bool use_ckey = false;
    };
    std::vector<D3dOverlay> _d3d_overlays;
    D3dState* _d3d = nullptr;
    uint32_t _vt_shfolder = 0, _vt_shmalloc = 0, _vt_shenum = 0, _vt_shlink = 0, _vt_shpersist = 0;
    uint32_t _sh_folder_obj = 0, _sh_malloc_obj = 0, _sh_enum_obj = 0, _sh_link_obj = 0, _sh_persist_obj = 0;
    uint32_t _dd_width = 640, _dd_height = 480, _dd_bpp = 8;
    uint32_t _dd_primary = 0;
    uint32_t _dd_palette = 0;
    uint64_t _last_present_ns = 0;
    bool _dd_present_dirty = false;
    std::vector<uint32_t> _dd_lut565;
    std::vector<uint32_t> _dd_lut555;
    std::vector<uint32_t> _dsb_handles;
    std::vector<DSoundBuffer*> _dsb_list;
    uint32_t _dsb_playing_count = 0;
};

} // namespace vrtl
