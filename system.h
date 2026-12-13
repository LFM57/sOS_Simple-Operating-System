#ifndef SYSTEM_H
#define SYSTEM_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "vfs.h"

/* --- I/O Functions (Hardware) --- */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ( "outb %0, %1" : : "a"(val), "Nd"(port) );
}
static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ( "inb %1, %0" : "=a"(ret) : "Nd"(port) );
    return ret;
}
static inline uint16_t inw(uint16_t port) {
    uint16_t ret;
    __asm__ volatile ("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile ( "inl %1, %0" : "=a"(ret) : "Nd"(port) );
    return ret;
}
static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile ( "outl %0, %1" : : "a"(val), "Nd"(port) );
}
static inline uint32_t irq_save_disable(void) {
    uint32_t eflags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(eflags));
    return eflags;
}
static inline void irq_restore(uint32_t eflags) {
    __asm__ volatile("push %0; popf" :: "r"(eflags));
}
void ata_read_sector(uint32_t lba, uint8_t *buffer);

/* --- Tools (Utilities) --- */
int strcmp(const char *s1, const char *s2);
int strncmp(const char *s1, const char *s2, uint32_t n);
int fs_suggest_file(const char* target_name, char* out_suggestion);

/* --- Display (print.c) --- */
void clear_terminal();
void kprintf(const char* format, ...);
void kputc(char c);
void init_graphics(uint32_t phys_addr, uint32_t width, uint32_t height, uint32_t pitch, uint8_t bpp);
void put_pixel(uint32_t x, uint32_t y, uint32_t color);
void swap_buffers(void);
void flush_rect(int x, int y, int w, int h);
void bb_put_pixel(int x, int y, uint32_t color);
void bb_fill_rect(int x, int y, int w, int h, uint32_t color);
void bb_draw_rect_outline(int x, int y, int w, int h, uint32_t color);
void bb_draw_char(char c, int x, int y, uint32_t fg_color, uint32_t bg_color);
void bb_draw_char_transparent(char c, int x, int y, uint32_t fg_color);
void bb_draw_string(const char* str, int x, int y, uint32_t fg_color, uint32_t bg_color);
void bb_draw_string_transparent(const char* str, int x, int y, uint32_t fg_color);
void bb_draw_sprite(const uint32_t* sprite, uint32_t width, uint32_t height, int x, int y);
void bb_blit_surface(const uint32_t* src, int src_w, int src_h, int dst_x, int dst_y);
void bb_set_clip(int x, int y, int w, int h);
void bb_reset_clip(void);
void surface_draw_char(uint32_t* surface, int surf_w, int surf_h, char c, int x, int y, uint32_t fg_color, uint32_t bg_color);
void gui_terminal_before_resize(void);
void gui_terminal_after_resize(void);
void gui_terminal_scroll_lines(int delta_lines);
void gui_terminal_scroll_page(int delta_pages);
void gui_terminal_process_scroll(void);
extern int is_graphics_mode;
extern int is_gui_mode;
extern uint32_t term_fg_color;
extern uint32_t term_bg_color;
extern uint32_t g_width;
extern uint32_t g_height;
extern uint32_t g_pitch;
extern uint32_t g_bpp;
extern uint32_t* backbuffer;
extern int cursor_x;
extern int cursor_y;
extern int show_cursor;
void draw_char(char c, uint32_t x, uint32_t y, uint32_t fg_color, uint32_t bg_color);
void draw_string(const char* str, uint32_t x, uint32_t y, uint32_t fg_color, uint32_t bg_color);
void draw_sprite(const uint32_t* sprite, uint32_t width, uint32_t height, uint32_t x, uint32_t y);
void draw_test_logo(uint32_t start_x, uint32_t start_y);

/* --- Descriptors (gdt_idt.c) --- */
void init_gdt();
void init_idt();
void idt_set_gate(uint8_t num, uint32_t base, uint16_t sel, uint8_t flags);
void set_kernel_stack(uint32_t stack);

/* --- Memory --- */
#define USER_WIN_MAP_BASE   0x0C000000U
#define USER_WIN_MAP_STRIDE 0x00400000U
#define KERNEL_STACK_SIZE   16384U

extern uint32_t _kernel_end;
extern uint32_t total_ram_kb;
extern uint32_t kernel_page_directory[1024];
void init_pmm(uint32_t ram_kb);
void* pmm_alloc_page();
void pmm_free_page(void* ptr);
void* alloc_kernel_stack(int task_id);
void free_kernel_stack(void* stack_base);
void init_paging();
void init_heap();
void* kmalloc(size_t size);
void kfree(void* ptr);
int map_page_pd(uint32_t* pd, uint32_t virt, uint32_t phys, uint32_t flags);
void unmap_page_pd(uint32_t* pd, uint32_t virt);
uint32_t virt_to_phys_pd(uint32_t* pd, uint32_t virt);
int map_page(uint32_t virt, uint32_t phys);
int is_valid_user_ptr(uint32_t ptr);
int is_valid_user_range(uint32_t ptr, uint32_t size);
int is_valid_user_string(const char* str);  
void cleanup_task_memory(int id);

/* --- Hardware (kernel.c) --- */
extern volatile uint32_t timer_ticks;
extern volatile int in_interrupt;
void init_pic();
void pic_enable_irq(uint8_t irq);
void init_serial();
void init_pit();
typedef struct {
    uint32_t gs;
    uint32_t fs;
    uint32_t es;
    uint32_t ds;
    uint32_t ebp;
    uint32_t edi;
    uint32_t esi;
    uint32_t edx;
    uint32_t ecx;
    uint32_t ebx;
    uint32_t eip;
    uint32_t cs;
    uint32_t eflags;
    uint32_t esp;
    uint32_t ss;
} __attribute__((packed)) syscall_frame_t;

uint32_t syscall_handler(uint32_t syscall_num, uint32_t arg1, uint32_t arg2, uint32_t arg3, syscall_frame_t* frame);
int sys_fork(syscall_frame_t* frame);
int sys_execve(const char* path, char* const argv[], char* const envp[]);
int sys_spawn(const char* path, char* const argv[]);
int sys_kill(int pid);
int sys_waitpid(int pid, int* status, int options);
int clipboard_set(const char* text, int len);
int clipboard_get(char* buf, int max_len);

/* --- Disk & File System (disk.c / fs.c) --- */
void ata_read_sector(uint32_t lba, uint8_t *buffer);
void init_fs();
void fs_ls(const char* target_path);
void fs_cd(const char* dirname);
void fs_cat(const char* filename);
void ata_write_sector(uint32_t lba, uint8_t *buffer);
void fs_mkdir(const char* dirname);
void fs_rm(const char* arg1, const char* arg2);
void fs_touch(const char* filename);
int fs_write(const char* filename, const char* text);
int fs_load_file(const char* filename, uint8_t** buffer_out, uint32_t* size_out);
int resolve_binary_path(const char* input, char* out_path, uint32_t max_len);
const char* get_current_path();
void fs_df(const char* arg);
void get_pmm_stats(uint32_t* out_total_kb, uint32_t* out_used_kb, uint32_t* out_free_kb);
void get_heap_stats(uint32_t* out_total_bytes, uint32_t* out_used_bytes, uint32_t* out_free_bytes);
void run_nano(const char* filename);
int fs_complete(const char* prefix, char* out_match, int* out_match_count, int print_matches);
int fs_get_matching_executables(const char* prefix, char matches[][32], int max_matches);
int fs_list_bin_executables(char matches[][32], int max_matches);
int fs_cp(const char* src_name, const char* dest_name);
void fs_mv(const char* src_name, const char* dest_name);
void fs_append(const char* filename, const char* text);
void fs_append_bytes(const char* filename, const uint8_t* data, uint32_t len);
int fat32_read_at(uint32_t first_cluster, uint32_t file_size, uint32_t offset, uint32_t count, uint8_t* buffer);
int fat32_write_at(uint32_t dir_sec, int dir_idx, uint32_t offset, uint32_t count, const uint8_t* buffer);

/* --- User System (Auth & Permissions) --- */
extern uint8_t current_uid;
extern char current_user[32];
int check_permission_byte(uint8_t sec_byte, int is_write);
void fs_chown(const char* filename, uint8_t new_uid);
void fs_chmod(const char* filename, uint8_t new_perms);
int get_user_info(const char* username, char* out_password, uint8_t* out_uid);
int check_password(const char* input_pass, const char* stored_str);
int kernel_gets(char* buffer, int max_len, int hidden, int allow_empty);
uint8_t get_active_uid(void);
void complete_user_login(const char* username, uint8_t uid);
void reset_session_state(void);
void system_reboot(void);
void system_shutdown(void);

/* --- File System Error Codes --- */
extern int fs_error;
#define FS_ERR_NONE 0
#define FS_ERR_NOT_FOUND 1
#define FS_ERR_PERMISSION 2

/* --- OTA Update State --- */
extern int ota_in_progress;
extern int ota_force_mode;
extern int ota_error_occurred;

/* --- Task & Shell Helpers (kernel.c) --- */
extern volatile int shell_input_enabled;
extern volatile int fg_task;
extern volatile int is_logging_out;
extern volatile int session_reset;
extern volatile int cmd_ready;
void create_task(void (*entry_point)());
int create_user_task(uint8_t* elf_buffer, uint32_t elf_size);
void kill_current_task(void);
void terminate_task(int id);
void print_shell_prompt(void);

/* --- Multitasking --- */
#define MAX_TASKS 16
#define MAX_OPEN_FILES 16

/* --- File descriptor types (VFS) --- */
#define TYPE_NONE   0
#define TYPE_TTY    1
#define TYPE_FILE   2
#define TYPE_SOCKET 3
#define TYPE_PIPE   4
#define TYPE_DIR    5

typedef struct {
    uint32_t size;
    uint8_t type;
    uint8_t sec_byte;
    uint16_t _pad;
    uint32_t inode;
} sos_stat_t;

typedef struct {
    uint32_t id;
    uint8_t state;
    uint8_t uid;
    uint8_t is_background;
    uint8_t is_user;
} sos_task_info_t;

typedef struct {
    uint32_t total_ram_kb;
    uint32_t used_ram_kb;
    uint32_t free_ram_kb;
    uint32_t heap_total_bytes;
    uint32_t heap_used_bytes;
    uint32_t heap_free_bytes;
    uint32_t uptime_ticks;
    uint8_t ip[4];
    uint8_t subnet[4];
    uint8_t gateway[4];
    uint8_t dns[4];
    uint8_t net_installed;
    uint8_t net_link_up;
    uint16_t _pad;
    uint32_t task_count;
    sos_task_info_t tasks[MAX_TASKS];
} sos_sysinfo_t;

typedef struct task task_t;

typedef struct wait_node {
    task_t* task;
    struct wait_node* next;
} wait_node_t;

typedef struct {
    wait_node_t* head;
} wait_queue_t;

void sleep_on(wait_queue_t* queue);
void wake_up(wait_queue_t* queue);
void yield(void);
extern wait_queue_t console_queue;
extern wait_queue_t exit_queue;

typedef struct {
    uint8_t dest_ip[4];
    uint16_t dest_port;
    uint8_t* payload;
    uint32_t len;
} sendto_args_t;

typedef struct {
    int is_used;
    int type;           /* TYPE_NONE, TYPE_TTY, TYPE_FILE, TYPE_SOCKET, TYPE_PIPE */
    uint32_t flags;     /* Open flags (O_RDONLY, O_WRONLY, O_RDWR, O_APPEND, etc.) */
    uint32_t offset;    /* Current byte offset for TYPE_FILE */
    struct vfs_node* node;
} file_descriptor_t;

struct task {
    uint32_t esp;
    uint32_t kernel_esp;
    uint32_t id;
    volatile uint8_t state; 
    uint8_t uid;
    uint8_t is_background;
    
    uint32_t* page_directory;
    void* code_page;
    void* user_stack;
    void* kernel_stack;
    uint32_t prog_break;
    wait_node_t wait_node;
    wait_queue_t* waiting_on;
    file_descriptor_t open_files[MAX_OPEN_FILES];
};

#endif