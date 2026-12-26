#pragma once
#include "recomp_runtime.h"
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define WA_ARENA_SIZE        0x38000000u
#define WA_TEB_VA            0x00050000u
#define WA_CMDLINE_VA        0x00060000u
#define WA_ENV_VA            0x00064000u
#define WA_STACK_TOP         0x003f0000u
#define WA_HEAP_START        0x01000000u
#define WA_HEAP_LIMIT        0x1f000000u

// Synthetic external code VAs routed via wa_dispatch_external()
#define WA_THUNK_BASE        0x20000000u
#define WA_THUNK_LIMIT       0x20010000u
#define WA_COM_BASE          0x20010000u
#define WA_COM_LIMIT         0x20020000u
#define WA_WNDPROC_BASE      0x20020000u
#define WA_WNDPROC_LIMIT     0x20021000u

#define WA_MAX_THUNKS        1024
#define WA_MAX_FILES         512
#define WA_MAX_FINDS         64
#define WA_MAX_MAPPINGS      64
#define WA_MAX_REG_ENTRIES   512
#define WA_MAX_REG_HANDLES   128
#define WA_MAX_ATOMS         512
#define WA_MAX_CLASSES       128
#define WA_MAX_WINDOWS       1024
#define WA_MAX_PROPS         32
#define WA_MAX_MSGS          2048
#define WA_MAX_TIMERS        64
#define WA_MAX_GDI_OBJS      4096
#define WA_MAX_DCS           256
#define WA_MAX_LB_ITEMS      512

typedef enum {
    WA_CTRL_GENERIC = 0,
    WA_CTRL_DIALOG  = 1,
    WA_CTRL_BUTTON  = 2,
    WA_CTRL_STATIC  = 3,
    WA_CTRL_EDIT    = 4,
    WA_CTRL_LISTBOX = 5,
    WA_CTRL_SCROLLBAR = 6,
} WACtrlKind;

typedef struct {
    char dll[64];
    char name[96];
} WAThunk;

typedef struct {
    FILE* fp;
    bool is_write;
    char path[512];
} WAFileSlot;

typedef struct {
    bool active;
    char dir[512];
    char pattern[128];
    void* dirp;
    char** entries;
    bool* is_dirs;
    uint32_t* sizes;
    uint32_t count;
    uint32_t index;
} WAFindSlot;

typedef struct {
    bool active;
    uint32_t file_handle;
    uint32_t size;
    uint32_t view_va;
} WAMapping;

typedef struct {
    bool used;
    char key[192];
    char name[96];
    uint32_t type; // 1=REG_SZ, 3=REG_BINARY, 4=REG_DWORD
    uint32_t dword_val;
    uint8_t data[256];
    uint32_t data_len;
} WARegEntry;

typedef struct {
    bool used;
    char path[192];
} WARegHandle;

typedef struct {
    bool used;
    uint32_t id;
    char name[128];
} WAAtom;

typedef struct {
    bool used;
    char name[96];
    uint32_t style;
    uint32_t wndproc;
    int32_t cls_extra;
    int32_t wnd_extra;
    uint32_t hinstance;
    uint32_t hicon;
    uint32_t hcursor;
    uint32_t hbr_bg;
    WACtrlKind ctrl_kind;
} WAWndClass;

typedef struct {
    uint32_t key_atom;
    char key_name[64];
    uint32_t value;
} WAWndProp;

typedef struct {
    char text[192];
    uint32_t item_data;
    bool selected;
} WAListItem;

typedef struct {
    bool used;
    uint32_t hwnd;
    uint32_t parent;
    uint32_t owner;
    uint32_t wndproc;
    uint32_t dlgproc;
    WACtrlKind ctrl_kind;
    char class_name[96];
    char text[512];
    uint32_t style;
    uint32_t ex_style;
    uint32_t ctrl_id;
    int32_t x, y, w, h;
    bool visible;
    bool enabled;
    bool needs_paint;
    bool is_dialog;
    bool dialog_ended;
    int32_t dialog_result;
    uint32_t hfont;
    uint32_t hbitmap;
    uint32_t hicon;
    uint32_t user_data;
    uint32_t extra[16];
    WAWndProp props[WA_MAX_PROPS];
    uint32_t prop_count;
    // Control-specific state
    uint32_t btn_check_state; // 0=unchecked, 1=checked
    bool btn_pressed;         // authentic BUTTON pressed/capture state
    uint32_t edit_sel_start, edit_sel_end;
    uint32_t edit_limit;
    WAListItem* lb_items;
    uint32_t lb_count;
    uint32_t lb_cap;
    int32_t lb_cursel;
    int32_t lb_topindex;
    int32_t lb_item_height;
    int32_t sb_min, sb_max, sb_pos, sb_page;
} WAWindow;

typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
    uint32_t time;
    int32_t x, y;
} WAMsg;

typedef struct {
    bool active;
    uint32_t hwnd;
    uint32_t id;
    uint32_t period_ms;
    uint32_t next_fire_ms;
    uint32_t callback;
    uint32_t user_data;
    bool is_mm_timer;
    bool oneshot;
} WATimer;

typedef enum {
    WA_GDI_NONE = 0,
    WA_GDI_BITMAP,
    WA_GDI_BRUSH,
    WA_GDI_PEN,
    WA_GDI_FONT,
    WA_GDI_PALETTE,
    WA_GDI_REGION,
} WAGdiKind;

typedef struct {
    bool used;
    WAGdiKind kind;
    // Bitmap / DIB
    int32_t width, height;
    int32_t bpp;
    int32_t pitch;
    uint32_t bits_va;     // guest address of pixel buffer (for DIB sections)
    uint8_t* host_pixels; // host-owned RGBA or indexed buffer if not guest DIB
    uint32_t palette_rgba[256];
    uint32_t palette_count;
    // Brush / Pen
    uint32_t color;       // 0x00BBGGRR (Win32 COLORREF)
    int32_t pen_width;
    uint32_t style;
    // Font
    int32_t font_height;
    int32_t font_weight;
    char font_name[64];
} WAGdiObj;

typedef struct {
    bool used;
    uint32_t hwnd;
    uint32_t sel_bitmap;
    uint32_t sel_brush;
    uint32_t sel_pen;
    uint32_t sel_font;
    uint32_t sel_palette;
    uint32_t text_color;
    uint32_t bk_color;
    int32_t bk_mode;
    int32_t cur_x, cur_y;
    int32_t vport_ox, vport_oy;
    int32_t clip_l, clip_t, clip_r, clip_b;
    bool has_clip;
    bool is_screen;
} WADc;

typedef struct WAProcess {
    CpuContext cpu;
    const char* game_dir;
    const char* save_dir;
    uint32_t last_error;
    uint32_t heap_next;
    uint32_t free_blocks[27];
    uint32_t tls[64];
    uint64_t tls_used;
    uint64_t time_offset_ms;
    uint32_t boot_ms;
    uint64_t boot_us;
    uint64_t paused_us;
    uint32_t sleep_hint_ms;
    bool quit_posted;
    uint32_t exit_code;
    jmp_buf* exit_jump;

    // Dynamic GetProcAddress thunks
    WAThunk thunks[WA_MAX_THUNKS];
    uint32_t thunk_count;

    // Files, finds, mappings
    WAFileSlot files[WA_MAX_FILES];
    WAFindSlot finds[WA_MAX_FINDS];
    WAMapping mappings[WA_MAX_MAPPINGS];

    // Registry & atoms
    WARegEntry reg_entries[WA_MAX_REG_ENTRIES];
    WARegHandle reg_handles[WA_MAX_REG_HANDLES];
    WAAtom atoms[WA_MAX_ATOMS];

    // Window manager & UI
    WAWndClass classes[WA_MAX_CLASSES];
    WAWindow windows[WA_MAX_WINDOWS];
    int max_win_slot;
    uint32_t next_hwnd;
    uint32_t main_hwnd;
    uint32_t active_hwnd;
    uint32_t focus_hwnd;
    uint32_t capture_hwnd;
    uint32_t cbt_hook_proc;
    int32_t mouse_x, mouse_y;
    uint32_t mouse_buttons;
    uint8_t key_state[256];
    WAMsg msgs[WA_MAX_MSGS];
    uint32_t msg_head, msg_tail, msg_count;
    WATimer timers[WA_MAX_TIMERS];

    // GDI & framebuffer (640x480 frontend or match resolution)
    WAGdiObj gdi_objs[WA_MAX_GDI_OBJS];
    WADc dcs[WA_MAX_DCS];
    uint32_t fb_width, fb_height;
    uint32_t* fb_rgba; // 0xAABBGGRR or 0x00RRGGBB presenter buffer
    bool fb_dirty;
    uint64_t present_count;
    bool in_game_opengl;

    // OpenGL 1.1 state (for Renderer = 5)
    uint32_t gl_tex_w, gl_tex_h;
    uint32_t* gl_tex_rgba;
    uint32_t gl_bound_tex;
    uint32_t gl_next_tex;
    int32_t gl_vp_x, gl_vp_y, gl_vp_w, gl_vp_h;
    uint32_t gl_str_va[4];

    // Audio, coroutine & networking state
    void* audio_state;
    bool audio_muted;
    bool audio_paused;
    void* coro_state;
    void* net_state;

    // Android AAssetManager + dir_index VFS state
    void* android_asset_mgr;
    char asset_prefix[64];
    void* vfs_index;

    // Callbacks provided by host test or Android JNI
    void (*on_present)(struct WAProcess* p, const uint32_t* rgba, uint32_t w, uint32_t h);
    void (*on_idle)(struct WAProcess* p);
    void (*on_ime_request)(struct WAProcess* p, bool show, const char* text);
    bool ime_visible;
    bool in_match;
    bool hide_cursor;
    bool in_peek_message;
    uint32_t resume_str_va;
    uint32_t active_cam_mgr;
    uint32_t active_turn_mgr;
    void* host_userdata;
} WAProcess;

void wa_inject_mouse_move(WAProcess* p, int32_t x, int32_t y);
void wa_inject_mouse_button(WAProcess* p, int button, bool down, int32_t x, int32_t y);
void wa_inject_mouse_dblclk(WAProcess* p, int button, int32_t x, int32_t y);
void wa_inject_mouse_wheel(WAProcess* p, int32_t delta, int32_t x, int32_t y);
void wa_inject_key(WAProcess* p, uint32_t vk, bool down);
void wa_inject_char(WAProcess* p, uint32_t ch);
void wa_dump_window_tree(WAProcess* p);
bool wa_ui_is_point_in_edit(WAProcess* p, int32_t x, int32_t y);

typedef struct {
    bool open;
    int32_t slide_t; // 0..0x10000 (16.16 fixed-point slide progress)
    int32_t panel_x; // top-left X in game framebuffer pixels
    int32_t panel_y; // top-left Y in game framebuffer pixels
    int32_t panel_w; // native panel width in pixels
    int32_t panel_h; // native panel height in pixels
} WAWeaponPanelInfo;

bool wa_ui_get_weapon_panel_info(WAProcess* p, WAWeaponPanelInfo* out);
bool wa_ui_is_esc_menu_open(WAProcess* p);
bool wa_ui_get_esc_menu_rect(WAProcess* p, int32_t* out_x, int32_t* out_y,
                             int32_t* out_w, int32_t* out_h, uint32_t* out_state);
bool wa_ui_get_esc_menu_union_rect(WAProcess* p,
                                   int32_t* out_x, int32_t* out_y, int32_t* out_w, int32_t* out_h,
                                   int32_t* out_ux, int32_t* out_uy, int32_t* out_uw, int32_t* out_uh,
                                   uint32_t* out_state);
bool wa_ui_can_switch_worm(WAProcess* p);
bool wa_ui_is_targeting_mode(WAProcess* p);
void wa_ui_pan_camera(WAProcess* p, int32_t dx_px, int32_t dy_px);
void wa_ui_refocus_camera(WAProcess* p);
bool wa_ui_quit_match_to_menu(WAProcess* p);
void wa_ui_sync_in_match_cursor(WAProcess* p, int32_t gx, int32_t gy);
void wa_ui_get_window_origin(WAProcess* p, uint32_t hwnd, int32_t* out_x, int32_t* out_y);

static inline uint32_t wa_arg(CpuContext* cpu, unsigned idx) {
    return mem_rd32(cpu->mem, cpu->esp + 4u * (idx + 1u));
}

static inline void wa_ret(CpuContext* cpu, unsigned stdcall_args, uint32_t val) {
    cpu->eax = val;
    cpu->esp += (stdcall_args + 1u) * 4u;
}

// Initialization & teardown
void wa_process_init(WAProcess* p, uint8_t* arena, const char* game_dir, const char* save_dir);
void wa_process_destroy(WAProcess* p);
uint32_t wa_now_ms(WAProcess* p);
uint64_t wa_now_us(WAProcess* p);
void wa_set_resolution(WAProcess* p, uint32_t w, uint32_t h);

// Allocator & path / VFS helpers
uint32_t wa_heap_alloc(WAProcess* p, uint32_t bytes, bool zero);
uint32_t wa_heap_realloc(WAProcess* p, uint32_t ptr, uint32_t bytes, bool zero);
bool wa_heap_free(WAProcess* p, uint32_t ptr);
uint32_t wa_heap_size(WAProcess* p, uint32_t ptr);
bool wa_resolve_path(WAProcess* p, const char* win_path, bool for_write, char* out, size_t cap);
void wa_vfs_set_android_assets(WAProcess* p, void* aasset_mgr, const char* prefix);
void wa_vfs_destroy(WAProcess* p);
FILE* wa_vfs_open_read(WAProcess* p, const char* win_path);
bool wa_vfs_read_all(WAProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size);
bool wa_vfs_stat(WAProcess* p, const char* win_path, bool* out_is_dir, uint32_t* out_size);
bool wa_vfs_list_dir(WAProcess* p, const char* win_dir,
                     char*** out_names, bool** out_is_dirs, uint32_t** out_sizes, uint32_t* out_count);
bool wa_audio_decode_to_wav(const uint8_t* compressed, size_t len, uint8_t** out_wav, size_t* out_size);
uint32_t wa_register_thunk(WAProcess* p, const char* dll, const char* name);

// External call dispatchers
bool wa_dispatch_external(WAProcess* p, uint32_t va);
void recomp_import_call(CpuContext* ctx, uint32_t slot, const char* dll, const char* name);

// Per-DLL subsystem handlers (return true if handled)
bool wa_kernel32_call(WAProcess* p, const char* name);
bool wa_advapi32_call(WAProcess* p, const char* name);
bool wa_user32_call(WAProcess* p, const char* name);
bool wa_gdi32_call(WAProcess* p, const char* name);
bool wa_opengl_call(WAProcess* p, const char* name);
bool wa_ddraw_call(WAProcess* p, const char* name);
bool wa_audio_call(WAProcess* p, const char* dll, const char* name);
bool wa_leadtools_call(WAProcess* p, const char* dll, const char* name);
bool wa_net_call(WAProcess* p, const char* dll, const char* name);
bool wa_shell_misc_call(WAProcess* p, const char* dll, const char* name);

// UI / GDI / resource / audio helpers
void wa_ui_init(WAProcess* p);
void wa_gdi_init(WAProcess* p);
void wa_audio_destroy(WAProcess* p);
void wa_coroutine_destroy_all(WAProcess* p);
void wa_net_poll(WAProcess* p);
bool wa_net_has_active_session(WAProcess* p);
bool wa_net_wait_us(WAProcess* p, int wake_fd, uint32_t timeout_us);
int32_t wa_net_get_rtt_ms(WAProcess* p);
uint32_t wa_net_get_local_ipv4(void);
void wa_net_destroy(WAProcess* p);
void wa_leadtools_destroy(void);
bool wa_dsound_com_call(WAProcess* p, uint32_t va);
void wa_audio_mix_frames(WAProcess* p, float* out_stereo, uint32_t frame_count);
bool wa_ui_dispatch_builtin_wndproc(WAProcess* p, uint32_t va);
uint32_t wa_call_wndproc(WAProcess* p, uint32_t proc_va, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool wa_post_msg(WAProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool wa_post_msg_priority(WAProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
void wa_present_framebuffer(WAProcess* p);
bool wa_find_resource(WAProcess* p, uint32_t type_id, const char* type_name,
                      uint32_t res_id, const char* res_name,
                      uint32_t* out_data_va, uint32_t* out_size);
uint32_t wa_load_bitmap_resource(WAProcess* p, uint32_t res_id, const char* res_name);
