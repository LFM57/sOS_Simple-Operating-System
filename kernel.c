#include "system.h"
#include "elf.h"
#include "pci.h"
#include "net.h"
#include "e1000.h"
#include "crypto.h" 
#include "mouse.h"
#include "gui.h"

#define SOS_VERSION "3.0.0"

extern int fs_load_file(const char*, uint8_t**, uint32_t*);

/* Forward declarations to fix the implicit declaration warnings */
void custom_strcpy(char* dest, const char* src);
void logout_and_login(const char* message);
void execute_command(void);

void user_program() {
    __asm__ volatile ("mov $1, %eax; int $0x80");
    __asm__ volatile ("cli");
    while(1);
}

/* --- GLOBAL SECURITY AND INPUT VARIABLES --- */
uint8_t current_uid = 0;
char current_user[32] = "root";

volatile int is_kernel_gets_active = 0;
volatile int cmd_ready = 0;
volatile int ctrl_active = 0;
volatile int is_logging_out = 0;
volatile int shell_input_enabled = 1;
volatile int session_reset = 0; 
volatile int fg_task = -1; /* Tracks the currently blocking foreground task */
static int boot_text_mode = 0;

/* --- KEYBOARD INPUT RING BUFFER (FIFO) --- */
#define KBD_BUFFER_SIZE 128
static volatile char kbd_buffer[KBD_BUFFER_SIZE];
static volatile int kbd_head = 0;
static volatile int kbd_tail = 0;

void kbd_buf_put(char c) {
    int next = (kbd_head + 1) % KBD_BUFFER_SIZE;
    if (next != kbd_tail) {
        kbd_buffer[kbd_head] = c;
        kbd_head = next;
    }
}

int kbd_buf_has_char(void) {
    return kbd_head != kbd_tail;
}

char kbd_buf_get(void) {
    if (kbd_head == kbd_tail) return 0;
    char c = kbd_buffer[kbd_tail];
    kbd_tail = (kbd_tail + 1) % KBD_BUFFER_SIZE;
    return c;
}

void kbd_buf_clear(void) {
    kbd_head = 0;
    kbd_tail = 0;
}

char cmd_buffer[256];
int cmd_idx = 0;

/* --- OTA UPDATE SYSTEM STATE --- */
int ota_in_progress = 0;
int ota_force_mode = 0;
int ota_error_occurred = 0;
char ota_server_str[64] = {0};
char ota_server_host[64] = {0};
uint16_t ota_server_port = 80;

/* --- HISTORY AND INTERACTIVE EDITING --- */
#define HISTORY_MAX 5
char cmd_history[HISTORY_MAX][256];
int history_count = 0;
int history_index = -1;
char current_input_save[256];     /* Save the command currently being written before using arrow keys */
volatile int cursor_pos = 0;      /* Current cursor position in cmd_buffer (independent of cmd_idx) */

/* --- BASIC SYSTEM COMMANDS --- */
const char* system_commands[] = {
    "help", "clear", "uptime", "ram", "free", "ls", "cd", 
    "mkdir", "rm", "touch", "write", "cat", "echo",
    "loop", "run", "ps", "kill", "df", "about", "uname",
    "shutdown", "logout", "whoami", "chown", "chmod", "su", "sudo",
    "userlist", "nano", "passwd", "cp", "mv", "hex",
    "ifconfig", "wget", "update", "lock", "crash", "startgui"
};
unsigned int num_system_commands = sizeof(system_commands) / sizeof(system_commands[0]);

void init_task_fds(task_t* task) {
    /* Step 1: Set all slots to zero (close everything by default) */
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        task->open_files[i].is_used = 0;
        task->open_files[i].type = TYPE_NONE;
        task->open_files[i].flags = 0;
        task->open_files[i].offset = 0;
        task->open_files[i].node = NULL;
    }
    
    /* Step 2: Configure standard streams (stdin, stdout, stderr) to the Terminal */
    // FD 0: stdin (Standard Input)
    task->open_files[0].is_used = 1;
    task->open_files[0].type = TYPE_TTY;
    task->open_files[0].flags = O_RDONLY;
    task->open_files[0].node = vfs_get_tty_node();

    // FD 1: stdout (Standard Output)
    task->open_files[1].is_used = 1;
    task->open_files[1].type = TYPE_TTY;
    task->open_files[1].flags = O_WRONLY;
    task->open_files[1].node = vfs_get_tty_node();

    // FD 2: stderr (Standard Error)
    task->open_files[2].is_used = 1;
    task->open_files[2].type = TYPE_TTY;
    task->open_files[2].flags = O_WRONLY;
    task->open_files[2].node = vfs_get_tty_node();
}

/* Add a validated command to the history (5-element FIFO method) */
void history_add(const char* cmd) {
    if (cmd[0] == '\0') return;
    
    /* Avoids saving two times in a row the same command */
    if (history_count > 0 && strcmp(cmd_history[history_count - 1], cmd) == 0) {
        return;
    }
    
    if (history_count < HISTORY_MAX) {
        custom_strcpy(cmd_history[history_count], cmd);
        history_count++;
    } else {
        /* Shift the history to the left to make room */
        for (int i = 0; i < HISTORY_MAX - 1; i++) {
            custom_strcpy(cmd_history[i], cmd_history[i + 1]);
        }
        custom_strcpy(cmd_history[HISTORY_MAX - 1], cmd);
    }
}

/* Cleanly replace the line currently being edited with a history line */
void replace_cmd_buffer(const char* new_str) {
    /* 1. Move the cursor to the far right to align it with the end of the line */
    int shift_to_end = cmd_idx - cursor_pos;
    for (int i = 0; i < shift_to_end; i++) {
        kputc(cmd_buffer[cursor_pos + i]);
    }
    /* 2. Deletes previous terminal line */
    for (int i = 0; i < cmd_idx; i++) {
        kputc('\b'); kputc(' '); kputc('\b');
    }
    /* 3. Copies the new command */
    custom_strcpy(cmd_buffer, new_str);
    cmd_idx = 0;
    while (cmd_buffer[cmd_idx]) cmd_idx++;
    cursor_pos = cmd_idx;
    /* 4. Displays the new command */
    for (int i = 0; i < cmd_idx; i++) {
        kputc(cmd_buffer[i]);
    }
}

/* --- STRING TOOLS --- */
void custom_strcpy(char* dest, const char* src) { 
    while((*dest++ = *src++)); 
}

int strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) { s1++; s2++; }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

int strncmp(const char *s1, const char *s2, uint32_t n) {
    while (n && *s1 && (*s1 == *s2)) {
        s1++;
        s2++;
        n--;
    }
    if (n == 0) return 0;
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

struct multiboot_info {
    uint32_t flags; uint32_t mem_lower; uint32_t mem_upper;
    uint32_t boot_device; uint32_t cmdline; uint32_t mods_count; uint32_t mods_addr;
    uint32_t syms[4]; uint32_t mmap_length; uint32_t mmap_addr;
    uint32_t drives_length; uint32_t drives_addr; uint32_t config_table;
    uint32_t boot_loader_name; uint32_t apm_table;
    uint32_t vbe_control_info; uint32_t vbe_mode_info; uint16_t vbe_mode;
    uint16_t vbe_interface_seg; uint16_t vbe_interface_off; uint16_t vbe_interface_len;
    /* Framebuffer info (GRUB Multiboot 1 extension) */
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t framebuffer_bpp;
    uint8_t framebuffer_type;
    uint8_t color_info[6];
} __attribute__((packed));

/* --- MULTITASKING (Context Switching) --- */
#define IDLE_TASK_ID (MAX_TASKS - 1)
task_t tasks[MAX_TASKS];
int current_task = -1;
wait_queue_t console_queue = {0};
wait_queue_t exit_queue = {0};

static void remove_wait_node(wait_queue_t* queue, wait_node_t* node) {
    if (!queue || !node) return;
    if (queue->head == node) {
        queue->head = node->next;
        return;
    }
    wait_node_t* prev = queue->head;
    while (prev && prev->next != node) {
        prev = prev->next;
    }
    if (prev) {
        prev->next = node->next;
    }
}

void sleep_on(wait_queue_t* queue) {
    if (!queue || current_task < 0 || current_task == IDLE_TASK_ID) return;

    uint32_t eflags = irq_save_disable();

    task_t* t = &tasks[current_task];
    if (t->state == 3) {
        irq_restore(eflags);
        kill_current_task();
    }

    t->wait_node.task = t;
    t->wait_node.next = queue->head;
    queue->head = &t->wait_node;
    t->waiting_on = queue;

    t->state = 4; /* BLOCKED */

    yield();

    if (t->waiting_on == queue) {
        remove_wait_node(queue, &t->wait_node);
        t->waiting_on = NULL;
        t->wait_node.next = NULL;
    }

    if (t->state == 3) {
        irq_restore(eflags);
        kill_current_task();
    }

    irq_restore(eflags);
}

void wake_up(wait_queue_t* queue) {
    if (!queue) return;
    uint32_t eflags = irq_save_disable();

    wait_node_t* curr = queue->head;
    queue->head = NULL;
    while (curr) {
        wait_node_t* next = curr->next;
        curr->next = NULL;
        if (curr->task) {
            if (curr->task->waiting_on == queue) {
                curr->task->waiting_on = NULL;
            }
            if (curr->task->state == 4) {
                curr->task->state = 2; /* READY */
            }
        }
        curr = next;
    }

    irq_restore(eflags);
}

void terminate_task(int id) {
    if (id <= 0 || id >= IDLE_TASK_ID) return;
    uint32_t eflags = irq_save_disable();
    if (tasks[id].state != 0) {
        if (tasks[id].waiting_on != NULL) {
            remove_wait_node(tasks[id].waiting_on, &tasks[id].wait_node);
            tasks[id].waiting_on = NULL;
            tasks[id].wait_node.next = NULL;
        }
        tasks[id].state = 3;
    }
    irq_restore(eflags);
}

static void idle_task_entry(void) {
    while (1) {
        __asm__ volatile("sti; hlt");
    }
}

static void create_idle_task(void) {
    int id = IDLE_TASK_ID;
    uint32_t* stack = (uint32_t*)alloc_kernel_stack(id);
    if (!stack) return;
    uint32_t* top = (uint32_t*)((uint32_t)stack + KERNEL_STACK_SIZE);

    *(--top) = 0x202;                /* EFLAGS (IF=1) */
    *(--top) = 0x08;                 /* CS (Kernel Code) */
    *(--top) = (uint32_t)idle_task_entry;

    *(--top) = 0; *(--top) = 0; *(--top) = 0; *(--top) = 0;
    *(--top) = 0; *(--top) = 0; *(--top) = 0; *(--top) = 0;

    *(--top) = 0x10; *(--top) = 0x10; *(--top) = 0x10; *(--top) = 0x10;

    tasks[id].esp = (uint32_t)top;
    tasks[id].kernel_esp = (uint32_t)stack + KERNEL_STACK_SIZE;
    tasks[id].kernel_stack = (void*)stack;
    tasks[id].user_stack = NULL;
    tasks[id].code_page = NULL;
    tasks[id].id = id;
    tasks[id].uid = 0;
    tasks[id].page_directory = kernel_page_directory;
    tasks[id].waiting_on = NULL;
    tasks[id].wait_node.task = &tasks[id];
    tasks[id].wait_node.next = NULL;
    init_task_fds(&tasks[id]);
    tasks[id].state = 2; /* Always READY */
    tasks[id].is_background = 1;
}

uint8_t get_active_uid() {
    if (current_task == -1) return current_uid; /* Security fallback on startup */
    if (current_task == 0) {
        return current_uid; /* Shell (PID 0) always follows active session's UID */
    }
    return tasks[current_task].uid; /* Other tasks use their creator's UID */
}

void init_multitasking() {
    for(int i = 0; i < MAX_TASKS; i++) {
        tasks[i].state = 0;
        tasks[i].waiting_on = NULL;
        tasks[i].wait_node.task = &tasks[i];
        tasks[i].wait_node.next = NULL;
    }
    
    tasks[0].id = 0;
    tasks[0].state = 1;
    tasks[0].uid = 0; /* The original shell belongs to root */
    tasks[0].page_directory = kernel_page_directory;
    tasks[0].is_background = 0;
    current_task = 0;

    init_task_fds(&tasks[0]);
    create_idle_task();
}

uint32_t schedule(uint32_t current_esp) {
    if (current_task == -1) return current_esp;

    /* Clean up background zombie tasks while running safely in another task's context */
    for (int i = 1; i < IDLE_TASK_ID; i++) {
        if (tasks[i].state == 3 && i != current_task && tasks[i].is_background) {
            cleanup_task_memory(i);
        }
    }

    if (tasks[current_task].state == 1) {
        tasks[current_task].state = 2; 
    }
    tasks[current_task].esp = current_esp;

    int next_task = -1;
    for (int i = 0; i < IDLE_TASK_ID; i++) {
        int idx = (current_task + 1 + i) % IDLE_TASK_ID;
        if (tasks[idx].state == 2) {
            next_task = idx;
            break;
        }
    }

    if (next_task == -1) {
        next_task = IDLE_TASK_ID;
    }

    if (current_task != next_task) {
        current_task = next_task;
        
        /* Hardware address space switch */
        uint32_t new_pd = (uint32_t)tasks[current_task].page_directory;
        uint32_t current_cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(current_cr3));
        if (current_cr3 != new_pd) {
            __asm__ volatile("mov %0, %%cr3" :: "r"(new_pd));
        }

        set_kernel_stack(tasks[current_task].kernel_esp);
    }

    tasks[current_task].state = 1;
    return tasks[current_task].esp;
}

static void free_user_page_tables(uint32_t* pd, int clear_entries) {
    uint32_t win_pdi_start = USER_WIN_MAP_BASE >> 22;
    for (int i = 31; i < 64; i++) {
        if (pd[i] & 0x01) {
            uint32_t* pt = (uint32_t*)(pd[i] & 0xFFFFF000);
            if (i < (int)win_pdi_start) {
                for (int j = 0; j < 1024; j++) {
                    if (pt[j] & 0x01) pmm_free_page((void*)(pt[j] & 0xFFFFF000));
                }
            }
            pmm_free_page((void*)pt);
            if (clear_entries) {
                pd[i] = 0x02;
            }
        }
    }
}

void cleanup_task_memory(int id) {
    if (id == IDLE_TASK_ID) return;

    uint32_t eflags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(eflags));

    if (tasks[id].state == 0) {
        __asm__ volatile("push %0; popf" :: "r"(eflags));
        return;
    }
    if (tasks[id].waiting_on != NULL) {
        remove_wait_node(tasks[id].waiting_on, &tasks[id].wait_node);
        tasks[id].waiting_on = NULL;
        tasks[id].wait_node.next = NULL;
    }
    tasks[id].state = 0;

    /* [FIX ADDITION] Close and release all open file descriptors / sockets via VFS */
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (tasks[id].open_files[i].is_used) {
            if (tasks[id].open_files[i].node != NULL) {
                vfs_close(tasks[id].open_files[i].node);
            }
            
            /* Mark task file descriptor as closed */
            tasks[id].open_files[i].is_used = 0;
            tasks[id].open_files[i].type = TYPE_NONE;
            tasks[id].open_files[i].flags = 0;
            tasks[id].open_files[i].offset = 0;
            tasks[id].open_files[i].node = NULL;
        }
    }

    if (tasks[id].page_directory != kernel_page_directory && tasks[id].page_directory != NULL) {
        free_user_page_tables(tasks[id].page_directory, 0);
        pmm_free_page(tasks[id].page_directory);
    } else {
        if (tasks[id].code_page) pmm_free_page(tasks[id].code_page);
        if (tasks[id].user_stack) pmm_free_page(tasks[id].user_stack);
    }
    if (tasks[id].kernel_stack) free_kernel_stack(tasks[id].kernel_stack);
    
    tasks[id].code_page = NULL;
    tasks[id].user_stack = NULL;
    tasks[id].kernel_stack = NULL;
    tasks[id].page_directory = NULL;

    __asm__ volatile("push %0; popf" :: "r"(eflags));

    gui_destroy_windows_by_pid((uint32_t)id);
}

void kill_current_task() {
    __asm__ volatile("cli");
    if (current_task > 0) {
        tasks[current_task].state = 3; /* Mark as ZOMBIE */
        wake_up(&exit_queue);
    }
    while(1) {
        yield();
    }
}

void create_task(void (*entry_point)()) {
    uint32_t eflags = irq_save_disable();
    int id = -1;
    for(int i = 1; i < IDLE_TASK_ID; i++) {
        if (tasks[i].state == 0) {
            id = i;
            tasks[i].state = 5; /* TASK_INITIALIZING */
            break;
        }
    }
    irq_restore(eflags);
    if (id == -1) { kprintf("Error: Max threads reached.\n"); return; }

    uint32_t* stack = (uint32_t*)alloc_kernel_stack(id);
    if (!stack) {
        tasks[id].state = 0;
        kprintf("Error: Out of memory.\n");
        return;
    }
    uint32_t* top = (uint32_t*)((uint32_t)stack + KERNEL_STACK_SIZE);

    *(--top) = 0x202;                
    *(--top) = 0x08;                 
    *(--top) = (uint32_t)entry_point;

    *(--top) = 0; *(--top) = 0; *(--top) = 0; *(--top) = 0;
    *(--top) = 0; *(--top) = 0; *(--top) = 0; *(--top) = 0;

    *(--top) = 0x10; *(--top) = 0x10; *(--top) = 0x10; *(--top) = 0x10;

    tasks[id].esp = (uint32_t)top;
    tasks[id].kernel_esp = (uint32_t)stack + KERNEL_STACK_SIZE;
    tasks[id].kernel_stack = (void*)stack;
    tasks[id].user_stack = NULL;
    tasks[id].code_page = NULL;
    tasks[id].id = id;
    tasks[id].uid = current_uid; /* Saves the creator */
    tasks[id].page_directory = kernel_page_directory;
    tasks[id].waiting_on = NULL;
    tasks[id].wait_node.task = &tasks[id];
    tasks[id].wait_node.next = NULL;
    tasks[id].is_background = 0;
    init_task_fds(&tasks[id]);
    tasks[id].state = 2; 
}

void init_pic() {
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, 0xEC); outb(0xA1, 0xFF); 
}

void irq7_handler() {
    outb(0x20, 0x0B); /* Read Master PIC In-Service Register (ISR) */
    if (inb(0x20) & 0x80) {
        outb(0x20, 0x20); /* Real IRQ 7: send EOI to Master PIC */
    }
}

void irq15_handler() {
    outb(0xA0, 0x0B); /* Read Slave PIC In-Service Register (ISR) */
    if (inb(0xA0) & 0x80) {
        outb(0xA0, 0x20); /* Real IRQ 15: send EOI to Slave PIC */
    }
    outb(0x20, 0x20); /* Always send EOI to Master PIC for cascade line (IRQ 2) */
}

volatile uint32_t timer_ticks = 0;
volatile int in_interrupt = 0;
void init_pit() {
    uint32_t divisor = 1193180 / 100;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)((divisor >> 8) & 0xFF));
}

uint32_t timer_handler(uint32_t esp) {
    timer_ticks++;
    outb(0x20, 0x20); 
    if (timer_ticks % 50 == 0) {
        extern socket_t sockets[];
        for (int s = 0; s < MAX_SOCKETS; s++) {
            if (sockets[s].is_used && sockets[s].type == 2 && sockets[s].tcp_state == TCP_SYN_SENT) {
                wake_up(&sockets[s].wait_queue);
            }
        }
    }
    if (timer_ticks % 100 == 0) {
        gui_on_timer_tick();
    }
    return schedule(esp);
}

/* --- KEYBOARD & USER ENTRIES --- */

const char kbd_us_shift[128] = {
    0,  27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
  '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0,  'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
    0,  '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0, '*',
    0,  ' ', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '-', 0, 0, 0, '+', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

const char kbd_us[128] = {
    0,  27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
  '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0,  'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0, '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0, '*',
    0,  ' ', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '-', 0, 0, 0, '+', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

extern void kputc(char);

/* Secure synchronous read. Returns 1 on success, 0 if aborted with Ctrl+C */
int kernel_gets(char* buffer, int max_len, int hidden, int allow_empty) {
    int i = 0;
    is_kernel_gets_active = 1;
    while (i < max_len - 1) {
        while (!kbd_buf_has_char()) {
            if (gui_logout_requested && !is_logging_out) {
                buffer[0] = '\0';
                is_kernel_gets_active = 0;
                return 0;
            }
            sleep_on(&console_queue);
        }
        char c = kbd_buf_get();
        
        if (c == 3) { /* Ctrl+C pressed */
            if (is_logging_out) {
                /* Ctrl+C is not allowed on initial session login */
                continue;
            }
            buffer[0] = '\0';
            kprintf("^C\n");
            is_kernel_gets_active = 0;
            return 0;
        }
        else if (c == '\r' || c == '\n') { 
            if (!allow_empty && i == 0) continue; 
            kprintf("\n"); break; 
        }
        else if (c == '\b' || c == 127) { 
            if (i > 0) { i--; kprintf("\b \b"); } 
        } else if (c >= 32 && c <= 126) {
            buffer[i++] = c;
            if (hidden) kprintf("*"); else kprintf("%c", c);
        }
    }
    buffer[i] = '\0';
    is_kernel_gets_active = 0;
    return 1;
}

void handle_input_char(char c) {
    /* State machine to detect consecutive double tabs within 60 ticks (~600ms) */
    static int last_key_was_tab = 0;
    static uint32_t last_tab_tick = 0;

    if (c == 3) { /* Ctrl+C pressed */
        last_key_was_tab = 0;
        last_tab_tick = 0;
        kprintf("^C\n");
        cmd_idx = 0;
        cmd_buffer[0] = '\0';
        cursor_pos = 0;
        history_index = -1;
        kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m ", current_user, get_current_path(), current_uid == 0 ? '#' : '$');
        return;
    }

    int is_double_tab = (c == 9 && last_key_was_tab && (timer_ticks - last_tab_tick <= 60));
    if (c != 9) {
        last_key_was_tab = 0;
        last_tab_tick = 0;
    } else {
        last_key_was_tab = 1;
        last_tab_tick = timer_ticks;
    }

    if (c == '\r' || c == '\n') {
        kprintf("\n"); 
        cmd_buffer[cmd_idx] = '\0'; 
        
        history_add(cmd_buffer);
        history_index = -1; 
        
        cmd_ready = 1; 
    } 
    else if (c == '\b' || c == 127) { 
        if (cursor_pos > 0) { 
            cursor_pos--;
            /* Shift the remaining characters to the left */
            for (int i = cursor_pos; i < cmd_idx - 1; i++) {
                cmd_buffer[i] = cmd_buffer[i + 1];
            }
            cmd_idx--;
            cmd_buffer[cmd_idx] = '\0'; /* Maintain the null terminator after backspace */
            
            /* Updates display */
            kputc('\b');
            for (int i = cursor_pos; i < cmd_idx; i++) {
                kputc(cmd_buffer[i]);
            }
            kputc(' '); 
            
            /* Reposition the cursor at the deletion point */
            int shift_back = cmd_idx + 1 - cursor_pos;
            for (int i = 0; i < shift_back; i++) {
                kputc('\b');
            }
        } 
    }
    else if (c == 9) { /* Tabulation Key */
        int word_start = cursor_pos;
        while (word_start > 0 && cmd_buffer[word_start - 1] != ' ') {
            word_start--;
        }
        
        char prefix[64];
        int prefix_len = cursor_pos - word_start;
        if (prefix_len > 63) prefix_len = 63;
        for (int i = 0; i < prefix_len; i++) {
            prefix[i] = cmd_buffer[word_start + i];
        }
        prefix[prefix_len] = '\0';

        if (prefix_len == 0) {
            last_key_was_tab = 0; 
            last_tab_tick = 0;
            return; 
        }

        if (is_double_tab) {
            last_key_was_tab = 0;
            last_tab_tick = 0;
        }

        int match_count = 0;
        char single_match[256] = {0};

        int is_command_position = 0;
        int p = word_start;
        while (p > 0 && cmd_buffer[p - 1] == ' ') p--;
        if (p == 0) {
            is_command_position = 1;
        } else if (p > 0 && cmd_buffer[p - 1] == '|') {
            is_command_position = 1;
        } else {
            /* Check if previous token was "sudo" */
            int prev_end = p;
            int prev_start = prev_end;
            while (prev_start > 0 && cmd_buffer[prev_start - 1] != ' ' && cmd_buffer[prev_start - 1] != '|') {
                prev_start--;
            }
            int prev_len = prev_end - prev_start;
            if (prev_len == 4 &&
                cmd_buffer[prev_start] == 's' &&
                cmd_buffer[prev_start + 1] == 'u' &&
                cmd_buffer[prev_start + 2] == 'd' &&
                cmd_buffer[prev_start + 3] == 'o') {
                is_command_position = 1;
            }
        }

        int has_slash = 0;
        for (int i = 0; i < prefix_len; i++) {
            if (prefix[i] == '/') {
                has_slash = 1;
                break;
            }
        }

        if (is_command_position && !has_slash) {
            for (unsigned int i = 0; i < num_system_commands; i++) {
                int is_match = 1;
                for (int j = 0; j < prefix_len; j++) {
                    if (system_commands[i][j] != prefix[j]) {
                        is_match = 0;
                        break;
                    }
                }
                if (is_match) {
                    match_count++;
                    if (match_count == 1) {
                        custom_strcpy(single_match, system_commands[i]);
                    }
                }
            }

            static char exec_matches[32][32];
            int num_execs = fs_get_matching_executables(prefix, exec_matches, 32);
            for (int e = 0; e < num_execs; e++) {
                int already_sys = 0;
                for (unsigned int s = 0; s < num_system_commands; s++) {
                    if (strcmp(system_commands[s], exec_matches[e]) == 0) {
                        already_sys = 1;
                        break;
                    }
                }
                if (!already_sys) {
                    match_count++;
                    if (match_count == 1) {
                        custom_strcpy(single_match, exec_matches[e]);
                    }
                }
            }

            if (match_count == 1) {
                int slen = 0;
                while (single_match[slen]) slen++;
                if (cmd_buffer[cursor_pos] != ' ' && slen < 254) {
                    single_match[slen] = ' ';
                    single_match[slen + 1] = '\0';
                }
            }

            if (is_double_tab && match_count > 0) {
                kprintf("\n");
                for (unsigned int i = 0; i < num_system_commands; i++) {
                    int is_match = 1;
                    for (int j = 0; j < prefix_len; j++) {
                        if (system_commands[i][j] != prefix[j]) {
                            is_match = 0;
                            break;
                        }
                    }
                    if (is_match) {
                        kprintf("%s  ", system_commands[i]);
                    }
                }
                for (int e = 0; e < num_execs; e++) {
                    int already_sys = 0;
                    for (unsigned int s = 0; s < num_system_commands; s++) {
                        if (strcmp(system_commands[s], exec_matches[e]) == 0) {
                            already_sys = 1;
                            break;
                        }
                    }
                    if (!already_sys) {
                        kprintf("%s  ", exec_matches[e]);
                    }
                }
                kprintf("\n");
                kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m %s", current_user, get_current_path(), current_uid == 0 ? '#' : '$', cmd_buffer);
                int shift_back = cmd_idx - cursor_pos;
                for (int i = 0; i < shift_back; i++) {
                    kputc('\b');
                }
                last_key_was_tab = 0;
                last_tab_tick = 0;
            }
        } else {
            if (is_double_tab) {
                kprintf("\n");
                fs_complete(prefix, single_match, &match_count, 1); 
                kprintf("\n");
                kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m %s", current_user, get_current_path(), current_uid == 0 ? '#' : '$', cmd_buffer);
                int shift_back = cmd_idx - cursor_pos;
                for (int i = 0; i < shift_back; i++) {
                    kputc('\b');
                }
                last_key_was_tab = 0;
                last_tab_tick = 0;
            } else {
                fs_complete(prefix, single_match, &match_count, 0);
            }
        }

        if (match_count == 0) {
            last_key_was_tab = 0;
            last_tab_tick = 0;
        }

        if (match_count == 1 && !is_double_tab) {
            char* suffix = &single_match[prefix_len];
            int suffix_len = 0;
            while (suffix[suffix_len]) suffix_len++;
            
            if (suffix_len > 0 && suffix[suffix_len - 1] == ' ' && cmd_buffer[cursor_pos] == ' ') {
                suffix_len--;
            }
            if (suffix_len > 0 && suffix[suffix_len - 1] == '/' && cmd_buffer[cursor_pos] == '/') {
                suffix_len--;
            }

            if (cmd_idx + suffix_len < 255) {
                for (int i = cmd_idx + suffix_len - 1; i >= cursor_pos + suffix_len; i--) {
                    cmd_buffer[i] = cmd_buffer[i - suffix_len];
                }
                for (int i = 0; i < suffix_len; i++) {
                    cmd_buffer[cursor_pos + i] = suffix[i];
                }
                cmd_idx += suffix_len;
                cursor_pos += suffix_len;
                cmd_buffer[cmd_idx] = '\0'; /* Maintain the null terminator after autocomplete */
                
                for (int i = cursor_pos - suffix_len; i < cmd_idx; i++) {
                    kputc(cmd_buffer[i]);
                }
                int shift_back = cmd_idx - cursor_pos;
                for (int i = 0; i < shift_back; i++) {
                    kputc('\b');
                }
            }
            last_key_was_tab = 0;
            last_tab_tick = 0;
        }
    }
    else if (c == 17) { /* Up Arrow Key */
        if (history_count > 0) {
            if (history_index == -1) {
                custom_strcpy(current_input_save, cmd_buffer);
                history_index = history_count - 1;
            } else if (history_index > 0) {
                history_index--;
            }
            replace_cmd_buffer(cmd_history[history_index]);
        }
    }
    else if (c == 18) { /* Down Arrow Key */
        if (history_index != -1) {
            if (history_index < history_count - 1) {
                history_index++;
                replace_cmd_buffer(cmd_history[history_index]);
            } else {
                history_index = -1;
                replace_cmd_buffer(current_input_save);
            }
        }
    }
    else if (c == 20) { /* Left Arrow Key */
        if (cursor_pos > 0) {
            cursor_pos--;
            kputc('\b');
        }
    }
    else if (c == 21) { /* Right Arrow Key */
        if (cursor_pos < cmd_idx) {
            kputc(cmd_buffer[cursor_pos]);
            cursor_pos++;
        }
    }
    else if (cmd_idx < 255 && c >= 32 && c <= 126) { 
        for (int i = cmd_idx; i > cursor_pos; i--) {
            cmd_buffer[i] = cmd_buffer[i - 1];
        }
        cmd_buffer[cursor_pos] = c;
        cmd_idx++;
        cursor_pos++;
        cmd_buffer[cmd_idx] = '\0'; /* Maintain the null terminator after keyboard input */
        
        for (int i = cursor_pos - 1; i < cmd_idx; i++) {
            kputc(cmd_buffer[i]);
        }
        int shift_back = cmd_idx - cursor_pos;
        for (int i = 0; i < shift_back; i++) {
            kputc('\b');
        }
    }
}

volatile int shift_active = 0; /* Follows Shift state in RAM */
volatile int alt_active = 0;   /* Follows Alt state in RAM */

#define CLIPBOARD_MAX_BYTES 4096
static char kernel_clipboard[CLIPBOARD_MAX_BYTES];
static int kernel_clipboard_len = 0;

int clipboard_set(const char* text, int len) {
    if (!text) return -1;
    if (len < 0) {
        len = 0;
        while (text[len] && len < CLIPBOARD_MAX_BYTES - 1) len++;
    }
    if (len > CLIPBOARD_MAX_BYTES - 1) len = CLIPBOARD_MAX_BYTES - 1;
    uint32_t eflags = irq_save_disable();
    for (int i = 0; i < len; i++) {
        kernel_clipboard[i] = text[i];
    }
    kernel_clipboard[len] = '\0';
    kernel_clipboard_len = len;
    irq_restore(eflags);
    return len;
}

int clipboard_get(char* buf, int max_len) {
    if (!buf || max_len <= 0) return -1;
    uint32_t eflags = irq_save_disable();
    int copy_len = kernel_clipboard_len;
    if (copy_len > max_len - 1) copy_len = max_len - 1;
    for (int i = 0; i < copy_len; i++) {
        buf[i] = kernel_clipboard[i];
    }
    buf[copy_len] = '\0';
    irq_restore(eflags);
    return copy_len;
}

void keyboard_handler() {
    static int kbd_e0_prefix = 0;
    uint8_t scancode = inb(0x60);

    if (scancode == 0xE0) {
        kbd_e0_prefix = 1;
        outb(0x20, 0x20);
        return;
    }

    int is_e0 = kbd_e0_prefix;
    kbd_e0_prefix = 0;

    /* Ignore fake Shift sequences emitted around extended navigation/PrtSc keys */
    if (is_e0 && (scancode == 0x2A || scancode == 0xAA || scancode == 0x36 || scancode == 0xB6)) {
        outb(0x20, 0x20);
        return;
    }

    /* Track Ctrl, Shift, and Alt state (both left and E0-prefixed right keys) */
    if (scancode == 0x1D) {
        ctrl_active = 1;
    } else if (scancode == 0x9D) {
        ctrl_active = 0;
    } else if (scancode == 0x2A || scancode == 0x36) {
        shift_active = 1;
    } else if (scancode == 0xAA || scancode == 0xB6) {
        shift_active = 0;
    } else if (scancode == 0x38) {
        alt_active = 1;
    } else if (scancode == 0xB8) {
        alt_active = 0;
    }

    if (!(scancode & 0x80)) {
        /* Do not emit key events for standalone modifier key presses */
        if (scancode == 0x1D || scancode == 0x2A || scancode == 0x36 || scancode == 0x38) {
            outb(0x20, 0x20);
            return;
        }

        char ascii = 0;

        /* Direct mapping of navigation & editing keys */
        if (scancode == 0x48) ascii = GUI_KEY_UP;           /* Up Arrow -> ASCII 17 */
        else if (scancode == 0x50) ascii = GUI_KEY_DOWN;    /* Down Arrow -> ASCII 18 */
        else if (scancode == 0x4B) ascii = GUI_KEY_LEFT;    /* Left Arrow -> ASCII 20 */
        else if (scancode == 0x4D) ascii = GUI_KEY_RIGHT;   /* Right Arrow -> ASCII 21 */
        else if (scancode == 0x47) ascii = GUI_KEY_HOME;    /* Home -> ASCII 1 */
        else if (scancode == 0x4F) ascii = GUI_KEY_END;     /* End -> ASCII 5 */
        else if (scancode == 0x53) ascii = GUI_KEY_DELETE;  /* Delete -> ASCII 127 */
        else if (scancode == 0x49) ascii = GUI_KEY_PAGE_UP; /* Page Up -> ASCII 25 */
        else if (scancode == 0x51) ascii = GUI_KEY_PAGE_DOWN; /* Page Down -> ASCII 26 */
        else if (ctrl_active) {
            /* Ctrl Shortcuts */
            if (scancode == 0x1F) ascii = 19;       /* Ctrl+S */
            else if (scancode == 0x2D) ascii = 24;  /* Ctrl+X */
            else if (scancode == 0x2E) ascii = 3;   /* Ctrl+C */
            else if (scancode == 0x1E) ascii = 1;   /* Ctrl+A (Home) */
            else if (scancode == 0x12) ascii = 5;   /* Ctrl+E (End) */
        } else if (shift_active) {
            ascii = kbd_us_shift[scancode];
        } else {
            ascii = kbd_us[scancode];
        }

        if (is_gui_mode && is_gui_login) {
            if (ascii != 0) {
                gui_login_on_key_press(ascii);
            }
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode && is_gui_locked) {
            if (ascii != 0) {
                gui_lock_on_key_press(ascii);
            }
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode && ctrl_active && scancode == 0x26) {
            /* Ctrl+L locks the GUI session */
            gui_lock_screen();
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode && ctrl_active && scancode == 0x10) {
            /* Ctrl+Q exits GUI mode back to full-screen text shell */
            gui_request_exit();
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode && alt_active && scancode == 0x0F) {
            /* Alt+Tab cycles focus across open windows */
            gui_cycle_focus();
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode && alt_active && scancode == 0x3E) {
            /* Alt+F4 closes the focused window (minimizes built-in Terminal) */
            gui_close_focused_window();
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode && shift_active && (scancode == 0x49 || scancode == 0x51) &&
            gui_terminal_window && (gui_terminal_window->flags & WIN_VISIBLE) &&
            gui_get_focused_window() == gui_terminal_window) {
            /* Shift+PageUp / Shift+PageDown scrolls Terminal history */
            gui_terminal_scroll_page(scancode == 0x49 ? 1 : -1);
            outb(0x20, 0x20);
            return;
        }

        if (is_gui_mode &&
            !(gui_terminal_window && (gui_terminal_window->flags & WIN_VISIBLE) &&
              gui_get_focused_window() == gui_terminal_window)) {
            uint8_t modifiers = 0;
            if (shift_active) modifiers |= GUI_MOD_SHIFT;
            if (ctrl_active)  modifiers |= GUI_MOD_CTRL;
            if (alt_active)   modifiers |= GUI_MOD_ALT;

            char gui_key = ascii;
            if (gui_key == 0 && ctrl_active) {
                char base = shift_active ? kbd_us_shift[scancode] : kbd_us[scancode];
                if (base >= 'a' && base <= 'z') {
                    gui_key = (char)(base - 'a' + 1);
                } else if (base >= 'A' && base <= 'Z') {
                    gui_key = (char)(base - 'A' + 1);
                } else {
                    gui_key = base;
                }
            }
            uint8_t encoded_scancode = (uint8_t)(scancode | (is_e0 ? 0x80 : 0));
            gui_on_key_press(gui_key, modifiers, encoded_scancode);
        } else if (ctrl_active && !alt_active && shift_active && scancode == 0x2E &&
                   (!is_gui_mode || (gui_terminal_window && (gui_terminal_window->flags & WIN_VISIBLE) &&
                    gui_get_focused_window() == gui_terminal_window))) {
            clipboard_set(cmd_buffer, cmd_idx);
        } else if (ctrl_active && !alt_active && scancode == 0x2F &&
                   (!is_gui_mode || (gui_terminal_window && (gui_terminal_window->flags & WIN_VISIBLE) &&
                    gui_get_focused_window() == gui_terminal_window))) {
            for (int ci = 0; ci < kernel_clipboard_len; ci++) {
                char pc = kernel_clipboard[ci];
                if (!shell_input_enabled || is_kernel_gets_active) {
                    kbd_buf_put(pc);
                } else if (pc >= 32 && pc <= 126) {
                    handle_input_char(pc);
                }
            }
            wake_up(&console_queue);
        } else if (ascii != 0) {
            /* Scenario 1: A foreground task is running */
            if (ascii == 3 && fg_task != -1 && tasks[fg_task].state != 0) {
                kprintf("^C\n");
                terminate_task(fg_task);
                wake_up(&exit_queue);
            }
            /* Scenario 2: Active prompt or application (nano, wait_key, kernel_gets) */
            else if (!shell_input_enabled || is_kernel_gets_active) {
                kbd_buf_put(ascii);
            }
            /* Scenario 3: Shell command line */
            else if (shell_input_enabled) {
                handle_input_char(ascii);
            }
            wake_up(&console_queue);
        }
    }
    outb(0x20, 0x20);
}

void init_serial() {
    outb(0x3f8 + 1, 0x00); /* Disable all interrupts */
    outb(0x3f8 + 3, 0x80); /* Enable DLAB (set baud rate divisor) */
    outb(0x3f8 + 0, 0x03); /* Set divisor to 3 (lo byte) 38400 baud */
    outb(0x3f8 + 1, 0x00); /*                  (hi byte) */
    outb(0x3f8 + 3, 0x03); /* 8 bits, no parity, one stop bit */
    outb(0x3f8 + 2, 0xC7); /* Enable FIFO, clear them, with 14-byte threshold */
    outb(0x3f8 + 4, 0x0B); /* IRQs enabled (OUT2), RTS/DSR set */
    outb(0x3f8 + 1, 0x01); /* Enable Received Data Available interrupt */
}

void serial_handler() {
    if (inb(0x3f8 + 5) & 0x01) {
        char c = inb(0x3f8);
        if (is_gui_mode && (is_gui_locked || is_gui_login)) {
            outb(0x20, 0x20);
            return;
        }
        
        /* CRLF key sequence handling */
        static char last_char = 0;
        if (c == '\n' && last_char == '\r') {
            last_char = 0;
            outb(0x20, 0x20);
            return;
        }
        last_char = c;
        
        /* ANSI navigation sequence handling (PuTTY / Terminal) */
        /* WARNING: SHELL VIA SSH IS DEPRECATED AND WILL BE REMOVED IN FURTHER VERSIONS */
        static int escape_state = 0;
        if (c == 27) { escape_state = 1; outb(0x20, 0x20); return; } /* Escape */
        if (escape_state == 1 && c == '[') { escape_state = 2; outb(0x20, 0x20); return; }
        if (escape_state == 2) {
            escape_state = 0;
            if (c == 'A') c = 17;      /* Up Arrow */
            else if (c == 'B') c = 18; /* Down Arrow */
            else if (c == 'C') c = 21; /* Right Arrow */
            else if (c == 'D') c = 20; /* Left Arrow */
        } else {
            if (c == '\r') c = '\n';
        }
        
        if (!shell_input_enabled || is_kernel_gets_active) {
            kbd_buf_put(c);
        } else if (shell_input_enabled) {
            handle_input_char(c);
        }
        wake_up(&console_queue);
    }
    outb(0x20, 0x20);
}

char wait_key(void) {
    is_kernel_gets_active = 1;
    while (!kbd_buf_has_char()) {
        if (gui_logout_requested && !is_logging_out) {
            is_kernel_gets_active = 0;
            return 0;
        }
        sleep_on(&console_queue);
    }
    char c = kbd_buf_get();
    is_kernel_gets_active = 0;
    return c;
}

void background_loop() {
    int counter = 0;
    uint32_t last_tick = timer_ticks;
    while(1) {
        if (timer_ticks >= last_tick + 300) {
            kprintf("\n[Background Task] J'existe ! Compteur: %d\n", counter++);
            kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m %s", current_user, get_current_path(), current_uid == 0 ? '#' : '$', cmd_buffer); 
            
            /* Reposition the interactive cursor if the user was typing in the middle of a word */
            int shift_back = cmd_idx - cursor_pos;
            for (int i = 0; i < shift_back; i++) {
                kputc('\b');
            }
            last_tick = timer_ticks;
        }
        __asm__ volatile("hlt");
    }
}

#define MAX_EXEC_ARGS    16
#define MAX_EXEC_ARG_LEN 128

static int copy_user_argv(const char* fallback_arg0, char* const argv[], char out_args[][MAX_EXEC_ARG_LEN]) {
    int argc = 0;
    if (argv) {
        for (int i = 0; i < MAX_EXEC_ARGS; i++) {
            if (!is_valid_user_range((uint32_t)(argv + i), sizeof(char*))) return -1;
            const char* arg = argv[i];
            if (!arg) break;
            if (!is_valid_user_string(arg)) return -1;
            int j = 0;
            while (arg[j] && j < MAX_EXEC_ARG_LEN - 1) {
                out_args[argc][j] = arg[j];
                j++;
            }
            out_args[argc][j] = '\0';
            argc++;
        }
    } else if (fallback_arg0) {
        int j = 0;
        while (fallback_arg0[j] && j < MAX_EXEC_ARG_LEN - 1) {
            out_args[0][j] = fallback_arg0[j];
            j++;
        }
        out_args[0][j] = '\0';
        argc = 1;
    }
    return argc;
}

static uint32_t build_user_stack_args(uint32_t* ustack_phys, uint32_t ustack_virt,
                                      int argc, char args[][MAX_EXEC_ARG_LEN]) {
    uint8_t* stack_bytes = (uint8_t*)ustack_phys;
    uint32_t sp = 4096;
    uint32_t arg_vaddrs[MAX_EXEC_ARGS];

    if (argc < 0) argc = 0;
    if (argc > MAX_EXEC_ARGS) argc = MAX_EXEC_ARGS;

    for (int i = argc - 1; i >= 0; i--) {
        uint32_t len = 0;
        while (args[i][len]) len++;
        len++;
        if (sp < len + 128) {
            argc = i;
            break;
        }
        sp -= len;
        for (uint32_t k = 0; k < len; k++) {
            stack_bytes[sp + k] = (uint8_t)args[i][k];
        }
        arg_vaddrs[i] = ustack_virt + sp;
    }

    sp &= ~3U;
    uint32_t* top = (uint32_t*)(stack_bytes + sp);
    *(--top) = 0; /* argv[argc] = NULL */
    for (int i = argc - 1; i >= 0; i--) {
        *(--top) = arg_vaddrs[i];
    }
    uint32_t argv_ptr = ustack_virt + (uint32_t)((uint8_t*)top - stack_bytes);

    *(--top) = argv_ptr;
    *(--top) = (uint32_t)argc;
    *(--top) = 0; /* Dummy return address for _start(int argc, char** argv) */

    return ustack_virt + (uint32_t)((uint8_t*)top - stack_bytes);
}

static int create_user_task_with_args(uint8_t* elf_buffer, uint32_t elf_size,
                                      int argc, char args[][MAX_EXEC_ARG_LEN]) {
    /* 1. ELF Header Validation */
    if (!elf_buffer || elf_size < sizeof(Elf32_Ehdr)) {
        kprintf("Error: Invalid ELF size!\n");
        return -1;
    }

    Elf32_Ehdr* header = (Elf32_Ehdr*)elf_buffer;
    if (header->e_ident[0] != 0x7F || header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' || header->e_ident[3] != 'F') {
        kprintf("Error: Invalid ELF magic!\n");
        return -1;
    }

    uint32_t ph_table_size = (uint32_t)header->e_phnum * sizeof(Elf32_Phdr);
    if (header->e_phoff > elf_size || ph_table_size > elf_size - header->e_phoff) {
        kprintf("Error: Corrupt ELF program header table!\n");
        return -1;
    }

    Elf32_Phdr* phdr = (Elf32_Phdr*)(elf_buffer + header->e_phoff);
    for (int i = 0; i < header->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD) {
            uint32_t vaddr = phdr[i].p_vaddr;
            uint32_t memsz = phdr[i].p_memsz;
            uint32_t filesz = phdr[i].p_filesz;
            uint32_t offset = phdr[i].p_offset;

            if (filesz > memsz || offset > elf_size || filesz > elf_size - offset) {
                kprintf("Error: ELF segment exceeds file bounds or memsz!\n");
                return -1;
            }
            if (vaddr < 0x08000000 || vaddr >= USER_WIN_MAP_BASE || memsz > USER_WIN_MAP_BASE - vaddr) {
                kprintf("Error: ELF segment out of bounds or overlaps kernel space.\n");
                return -1;
            }
        }
    }

    /* 2. Search for a free task slot */
    uint32_t slot_eflags = irq_save_disable();
    int id = -1;
    for(int i = 1; i < IDLE_TASK_ID; i++) {
        if (tasks[i].state == 0) {
            id = i;
            tasks[i].state = 5; /* TASK_INITIALIZING */
            break;
        }
    }
    irq_restore(slot_eflags);
    if (id == -1) { kprintf("Error: Max threads reached.\n"); return -1; }

    /* 3. Allocation of system and user stacks */
    uint32_t* kstack = (uint32_t*)alloc_kernel_stack(id);
    uint32_t* ustack = (uint32_t*)pmm_alloc_page();
    
    /* 4. Creation and initialization of the task's page directory */
    uint32_t* pd = (uint32_t*)pmm_alloc_page();
    if (!kstack || !ustack || !pd) {
        if (kstack) free_kernel_stack(kstack);
        if (ustack) pmm_free_page(ustack);
        if (pd) pmm_free_page(pd);
        tasks[id].state = 0;
        kprintf("Error: Out of physical memory.\n");
        return -1;
    }
    for(int i = 0; i < 1024; i++) pd[i] = kernel_page_directory[i];

    tasks[id].code_page = NULL;
    tasks[id].page_directory = pd;
    tasks[id].user_stack = (void*)ustack;
    tasks[id].kernel_stack = (void*)kstack;
    tasks[id].waiting_on = NULL;
    tasks[id].wait_node.task = &tasks[id];
    tasks[id].wait_node.next = NULL;
    for (int f = 0; f < MAX_OPEN_FILES; f++) {
        tasks[id].open_files[f].is_used = 0;
        tasks[id].open_files[f].node = NULL;
    }

    /* 5. Load PT_LOAD segments */
    uint32_t max_vaddr = 0;

    for (int i = 0; i < header->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD) {
            uint32_t vaddr = phdr[i].p_vaddr;
            uint32_t memsz = phdr[i].p_memsz;
            uint32_t filesz = phdr[i].p_filesz;
            uint32_t offset = phdr[i].p_offset;

            /* Calculate page alignment to map for this segment */
            uint32_t start_page = vaddr & 0xFFFFF000;
            uint32_t end_page = (vaddr + memsz + 4095) & 0xFFFFF000;

            /* Physical allocation and virtual mapping */
            for (uint32_t page = start_page; page < end_page; page += 4096) {
                void* phys = pmm_alloc_page();
                if (!phys) {
                    kprintf("Error: Out of physical memory while loading ELF segment.\n");
                    pmm_free_page(ustack);
                    tasks[id].user_stack = NULL;
                    tasks[id].state = 3;
                    cleanup_task_memory(id);
                    return -1;
                }
                /* Initialize the new page to zero */
                for (int k = 0; k < 1024; k++) ((uint32_t*)phys)[k] = 0;
                if (map_page_pd(pd, page, (uint32_t)phys, 0x07) < 0) {
                    pmm_free_page(phys);
                    kprintf("Error: Out of physical memory while mapping ELF segment.\n");
                    pmm_free_page(ustack);
                    tasks[id].user_stack = NULL;
                    tasks[id].state = 3;
                    cleanup_task_memory(id);
                    return -1;
                }
            }

            /*
             * TIP: To cleanly copy data to the target virtual address,
             * we temporarily switch to the new task's page directory. Since the
             * kernel is cloned into this directory, the operation is safe and there
             * is no risk of a crash.
            */
            uint32_t eflags = irq_save_disable();
            uint32_t old_cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(old_cr3));
            __asm__ volatile("mov %0, %%cr3" :: "r"(pd));

            /* Copy code/data from the ELF file */
            uint8_t* dest = (uint8_t*)vaddr;
            uint8_t* src = elf_buffer + offset;
            for (uint32_t j = 0; j < filesz; j++) {
                dest[j] = src[j];
            }
            
            /* BSS Initialisation (memsz - filesz) at zero */
            for (uint32_t j = filesz; j < memsz; j++) {
                dest[j] = 0;
            }

            /* Restore original memory space */
            __asm__ volatile("mov %0, %%cr3" :: "r"(old_cr3));
            irq_restore(eflags);

            if (vaddr + memsz > max_vaddr) {
                max_vaddr = vaddr + memsz;
            }
        }
    }

    /* 6. Map the user stack */
    uint32_t ustack_virt = 0x7FF0000;
    if (map_page_pd(pd, ustack_virt, (uint32_t)ustack, 0x07) < 0) {
        kprintf("Error: Out of physical memory while mapping user stack.\n");
        pmm_free_page(ustack);
        tasks[id].user_stack = NULL;
        tasks[id].state = 3;
        cleanup_task_memory(id);
        return -1;
    }

    /* 7. Prepare the kernel stack (starting context for IRET) */
    uint32_t user_esp = build_user_stack_args(ustack, ustack_virt, argc, args);
    uint32_t* top = (uint32_t*)((uint32_t)kstack + KERNEL_STACK_SIZE);

    *(--top) = 0x23;                     
    *(--top) = user_esp;  
    *(--top) = 0x202;                    
    *(--top) = 0x1B;                     
    *(--top) = header->e_entry;  /* The starting address is the actual ELF entry point */

    for(int i = 0; i < 8; i++) *(--top) = 0;
    *(--top) = 0x23; *(--top) = 0x23; *(--top) = 0x23; *(--top) = 0x23;

    tasks[id].esp = (uint32_t)top;
    tasks[id].kernel_esp = (uint32_t)kstack + KERNEL_STACK_SIZE;
    
    /*
     * prog_break (application heap limit): configured at the end
     * of the highest segment, rounded up to the next page.
     */
    tasks[id].prog_break = (max_vaddr + 4095) & 0xFFFFF000; 
    
    tasks[id].id = id;
    tasks[id].uid = current_uid;
    tasks[id].is_background = 0;
    tasks[id].waiting_on = NULL;
    tasks[id].wait_node.task = &tasks[id];
    tasks[id].wait_node.next = NULL;

    init_task_fds(&tasks[id]); /* stdin/stdout/stderr Initialisation */
    if (current_task >= 0) {
        for (int fd = 0; fd < 3; fd++) {
            if (tasks[current_task].open_files[fd].is_used &&
                tasks[current_task].open_files[fd].node != NULL) {
                tasks[id].open_files[fd] = tasks[current_task].open_files[fd];
                if (tasks[id].open_files[fd].node != vfs_get_tty_node()) {
                    tasks[id].open_files[fd].node->ref_count++;
                }
            }
        }
    }

    tasks[id].state = 2;
    return id; 
}

int create_user_task(uint8_t* elf_buffer, uint32_t elf_size) {
    return create_user_task_with_args(elf_buffer, elf_size, 0, NULL);
}

uint32_t sys_sbrk(int increment) {
    if (current_task == -1) return (uint32_t)-1;
    uint32_t old_break = tasks[current_task].prog_break;
    if (old_break == 0) return (uint32_t)-1;
    if (increment == 0) return old_break;
    if (increment < 0) return (uint32_t)-1;

    uint32_t new_break = old_break + (uint32_t)increment;

    /* [FIX ADDITION] Prevent user heap from growing into mapped windows or kernel space */
    if (new_break >= USER_WIN_MAP_BASE || new_break < old_break) {
        return (uint32_t)-1;
    }

    uint32_t* pd = tasks[current_task].page_directory;
    uint32_t start_page = ((old_break - 1) / 4096) + 1;
    uint32_t end_page = (new_break - 1) / 4096;
    
    for (uint32_t i = start_page; i <= end_page; i++) {
        void* phys = pmm_alloc_page();
        if (!phys) {
            for (uint32_t j = start_page; j < i; j++) {
                uint32_t mapped_phys = virt_to_phys_pd(pd, j * 4096);
                unmap_page_pd(pd, j * 4096);
                if (mapped_phys) pmm_free_page((void*)mapped_phys);
            }
            return (uint32_t)-1;
        }
        for (int k = 0; k < 1024; k++) ((uint32_t*)phys)[k] = 0;
        if (map_page_pd(pd, i * 4096, (uint32_t)phys, 0x07) < 0) {
            pmm_free_page(phys);
            for (uint32_t j = start_page; j < i; j++) {
                uint32_t mapped_phys = virt_to_phys_pd(pd, j * 4096);
                unmap_page_pd(pd, j * 4096);
                if (mapped_phys) pmm_free_page((void*)mapped_phys);
            }
            return (uint32_t)-1;
        }
    }
    
    tasks[current_task].prog_break = new_break;
    return old_break;
}

int is_valid_user_range(uint32_t ptr, uint32_t size) {
    if (current_task <= 0) return 1;
    if (tasks[current_task].page_directory == kernel_page_directory) return 1;
    
    // Protection against integer overflow during address addition
    if (ptr + size < ptr) return 0;
    
    uint32_t stack_start = 0x7FF0000;
    uint32_t stack_end   = 0x7FF1000; // Size: 4096 bytes
    uint32_t app_start   = 0x8000000;
    uint32_t app_end     = tasks[current_task].prog_break;
    
    // Case 1: The range lies entirely within the user stack space
    if (ptr >= stack_start && (ptr + size) <= stack_end) {
        return 1;
    }
    
    // Case 2: The range lies entirely within the user code/heap space
    if (ptr >= app_start && (ptr + size) <= app_end) {
        return 1;
    }

    // Case 3: The range lies within a win_map()-ed window canvas owned by current_task
    if (gui_is_mapped_user_range(current_task, ptr, size)) {
        return 1;
    }
    
    return 0; // Out of bounds or prohibited overlap
}

int is_valid_user_string(const char* str) {
    if (current_task <= 0) return 1;
    if (tasks[current_task].page_directory == kernel_page_directory) return 1;
    
    uint32_t ptr = (uint32_t)str;
    uint32_t stack_start = 0x7FF0000;
    uint32_t stack_end   = 0x7FF1000;
    uint32_t app_start   = 0x8000000;
    uint32_t app_end     = tasks[current_task].prog_break;
    
    uint32_t limit = 0;
    if (ptr >= stack_start && ptr < stack_end) {
        limit = stack_end;
    } else if (ptr >= app_start && ptr < app_end) {
        limit = app_end;
    } else {
        return 0; // Starting pointer outside the allocated space
    }
    
    // Traverse the string while ensuring no overflow out of the identified segment
    while (ptr < limit) {
        if (*(char*)ptr == '\0') {
            return 1;
        }
        ptr++;
    }
    return 0; // Limit reached without a null terminator
}

int is_valid_user_ptr(uint32_t ptr) {
    return is_valid_user_range(ptr, 1);
}

int sys_fork(syscall_frame_t* frame) {
    if (current_task < 0 || current_task == IDLE_TASK_ID) return -1;
    if (!frame || frame->cs != 0x1B) return -1;

    uint32_t eflags = irq_save_disable();
    int child_id = -1;
    for (int i = 1; i < IDLE_TASK_ID; i++) {
        if (tasks[i].state == 0) {
            child_id = i;
            tasks[i].state = 5; /* TASK_INITIALIZING */
            break;
        }
    }
    irq_restore(eflags);
    if (child_id == -1) return -1;

    task_t* parent = &tasks[current_task];
    task_t* child = &tasks[child_id];
    child->is_background = 0;
    child->user_stack = NULL;
    child->code_page = NULL;
    child->kernel_stack = NULL;
    child->page_directory = NULL;
    child->waiting_on = NULL;
    for (int f = 0; f < MAX_OPEN_FILES; f++) {
        child->open_files[f].is_used = 0;
        child->open_files[f].type = TYPE_NONE;
        child->open_files[f].flags = 0;
        child->open_files[f].offset = 0;
        child->open_files[f].node = NULL;
    }

    uint32_t* kstack = (uint32_t*)alloc_kernel_stack(child_id);
    if (!kstack) {
        child->state = 0;
        return -1;
    }
    child->kernel_stack = (void*)kstack;
    child->kernel_esp = (uint32_t)kstack + KERNEL_STACK_SIZE;

    uint32_t* child_pd = (uint32_t*)pmm_alloc_page();
    if (!child_pd) {
        free_kernel_stack(kstack);
        child->kernel_stack = NULL;
        child->state = 0;
        return -1;
    }
    for (int i = 0; i < 1024; i++) child_pd[i] = kernel_page_directory[i];
    child->page_directory = child_pd;

    /* Deep copy parent user-space pages (excluding shared win_map aperture) */
    if (parent->page_directory != kernel_page_directory && parent->page_directory != NULL) {
        uint32_t* parent_pd = parent->page_directory;
        int win_pdi_start = (int)(USER_WIN_MAP_BASE >> 22);
        for (int pdi = 31; pdi < win_pdi_start; pdi++) {
            if (parent_pd[pdi] & 0x01) {
                uint32_t* parent_pt = (uint32_t*)(parent_pd[pdi] & 0xFFFFF000);
                for (int pti = 0; pti < 1024; pti++) {
                    if (parent_pt[pti] & 0x01) {
                        uint32_t virt = (pdi << 22) | (pti << 12);
                        void* child_phys = pmm_alloc_page();
                        if (!child_phys) {
                            cleanup_task_memory(child_id);
                            return -1;
                        }
                        uint32_t* src = (uint32_t*)virt;
                        uint32_t* dst = (uint32_t*)child_phys;
                        for (int k = 0; k < 1024; k++) dst[k] = src[k];
                        if (map_page_pd(child_pd, virt, (uint32_t)child_phys, parent_pt[pti] & 0xFFF) < 0) {
                            pmm_free_page(child_phys);
                            cleanup_task_memory(child_id);
                            return -1;
                        }
                    }
                }
            }
        }
    }

    /* Clone open file descriptors */
    for (int f = 0; f < MAX_OPEN_FILES; f++) {
        child->open_files[f] = parent->open_files[f];
        if (child->open_files[f].is_used && child->open_files[f].node != NULL) {
            if (child->open_files[f].node != vfs_get_tty_node()) {
                child->open_files[f].node->ref_count++;
            }
        }
    }

    child->id = child_id;
    child->uid = parent->uid;
    child->is_background = parent->is_background;
    child->prog_break = parent->prog_break;
    child->user_stack = parent->user_stack;
    child->code_page = NULL;
    child->waiting_on = NULL;
    child->wait_node.task = child;
    child->wait_node.next = NULL;

    uint32_t* top = (uint32_t*)child->kernel_esp;

    *(--top) = frame->ss;
    *(--top) = frame->esp;
    *(--top) = frame->eflags | 0x200;
    *(--top) = frame->cs;
    *(--top) = frame->eip;

    /* pusha order (highest addr -> lowest addr): EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI */
    *(--top) = 0; /* Child returns 0 in EAX */
    *(--top) = frame->ecx;
    *(--top) = frame->edx;
    *(--top) = frame->ebx;
    *(--top) = 0; /* Ignored ESP slot */
    *(--top) = frame->ebp;
    *(--top) = frame->esi;
    *(--top) = frame->edi;

    *(--top) = frame->ds;
    *(--top) = frame->es;
    *(--top) = frame->fs;
    *(--top) = frame->gs;

    child->esp = (uint32_t)top;
    child->state = 2; /* READY */

    return child_id;
}

int sys_waitpid(int pid, int* status, int options) {
    (void)options;
    if (pid == -1) {
        while (1) {
            int has_children = 0;
            for (int i = 1; i < IDLE_TASK_ID; i++) {
                if (tasks[i].state == 3) {
                    cleanup_task_memory(i);
                    if (status) *status = 0;
                    return i;
                }
                if (tasks[i].state != 0) {
                    has_children = 1;
                }
            }
            if (!has_children) return -1;
            sleep_on(&exit_queue);
        }
    }

    if (pid <= 0 || pid >= MAX_TASKS) return -1;

    while (tasks[pid].state != 0 && tasks[pid].state != 3) {
        sleep_on(&exit_queue);
    }

    if (tasks[pid].state == 3) {
        cleanup_task_memory(pid);
    }
    if (status) {
        *status = 0;
    }
    return pid;
}

static int test_load_candidate(const char* candidate, char* out_path, uint32_t max_len) {
    uint8_t* test_buf = NULL;
    uint32_t test_size = 0;
    if (fs_load_file(candidate, &test_buf, &test_size)) {
        kfree(test_buf);
        uint32_t i = 0;
        while (candidate[i] && i < max_len - 1) { out_path[i] = candidate[i]; i++; }
        out_path[i] = '\0';
        return 1;
    }
    return 0;
}

int resolve_binary_path(const char* input, char* out_path, uint32_t max_len) {
    if (!input || input[0] == '\0' || !out_path || max_len == 0) return 0;

    int has_slash = 0;
    for (int i = 0; input[i]; i++) {
        if (input[i] == '/') { has_slash = 1; break; }
    }

    char candidate[160];

    if (has_slash) {
        /* Direct path */
        if (test_load_candidate(input, out_path, max_len)) return 1;

        /* Direct path with .sos */
        int ci = 0;
        while (input[ci] && ci < 150) { candidate[ci] = input[ci]; ci++; }
        candidate[ci++] = '.'; candidate[ci++] = 's';
        candidate[ci++] = 'o'; candidate[ci++] = 's'; candidate[ci] = '\0';
        if (test_load_candidate(candidate, out_path, max_len)) return 1;

        return 0;
    }

    /* 1. Current directory: <input> */
    if (test_load_candidate(input, out_path, max_len)) return 1;

    /* 2. Current directory: <input>.sos */
    int ci = 0;
    while (input[ci] && ci < 150) { candidate[ci] = input[ci]; ci++; }
    candidate[ci++] = '.'; candidate[ci++] = 's';
    candidate[ci++] = 'o'; candidate[ci++] = 's'; candidate[ci] = '\0';
    if (test_load_candidate(candidate, out_path, max_len)) return 1;

    /* 3. In /bin/: /bin/<input> */
    candidate[0] = '/'; candidate[1] = 'b'; candidate[2] = 'i';
    candidate[3] = 'n'; candidate[4] = '/';
    ci = 5;
    for (int j = 0; input[j] && ci < 150; j++) candidate[ci++] = input[j];
    candidate[ci] = '\0';
    if (test_load_candidate(candidate, out_path, max_len)) return 1;

    /* 4. In /bin/: /bin/<input>.sos */
    candidate[ci++] = '.'; candidate[ci++] = 's';
    candidate[ci++] = 'o'; candidate[ci++] = 's'; candidate[ci] = '\0';
    if (test_load_candidate(candidate, out_path, max_len)) return 1;

    return 0;
}

int sys_execve(const char* path, char* const argv[], char* const envp[]) {
    (void)envp;
    if (!path) return -1;
    if (current_task < 0 || current_task == IDLE_TASK_ID) return -1;

    uint8_t* elf_buf = NULL;
    uint32_t elf_size = 0;

    char resolved_path[128];
    if (!resolve_binary_path(path, resolved_path, sizeof(resolved_path))) {
        return -1;
    }

    char (*kargs)[MAX_EXEC_ARG_LEN] = (char (*)[MAX_EXEC_ARG_LEN])kmalloc(MAX_EXEC_ARGS * MAX_EXEC_ARG_LEN);
    if (!kargs) return -1;
    int argc = copy_user_argv(resolved_path, argv, kargs);
    if (argc < 0) {
        kfree(kargs);
        return -1;
    }

    if (!fs_load_file(resolved_path, &elf_buf, &elf_size)) {
        kfree(kargs);
        return -1;
    }

    if (elf_size < sizeof(Elf32_Ehdr)) {
        kfree(elf_buf);
        kfree(kargs);
        return -1;
    }
    Elf32_Ehdr* header = (Elf32_Ehdr*)elf_buf;
    if (header->e_ident[0] != 0x7F || header->e_ident[1] != 'E' ||
        header->e_ident[2] != 'L' || header->e_ident[3] != 'F') {
        kfree(elf_buf);
        kfree(kargs);
        return -1;
    }

    uint32_t ph_table_size = (uint32_t)header->e_phnum * sizeof(Elf32_Phdr);
    if (header->e_phoff > elf_size || ph_table_size > elf_size - header->e_phoff) {
        kfree(elf_buf);
        kfree(kargs);
        return -1;
    }

    Elf32_Phdr* phdr = (Elf32_Phdr*)(elf_buf + header->e_phoff);
    for (int i = 0; i < header->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD) {
            uint32_t vaddr = phdr[i].p_vaddr;
            uint32_t memsz = phdr[i].p_memsz;
            uint32_t filesz = phdr[i].p_filesz;
            uint32_t offset = phdr[i].p_offset;

            if (filesz > memsz || offset > elf_size || filesz > elf_size - offset) {
                kfree(elf_buf);
                kfree(kargs);
                return -1;
            }
            if (vaddr < 0x08000000 || vaddr >= USER_WIN_MAP_BASE || memsz > USER_WIN_MAP_BASE - vaddr) {
                kfree(elf_buf);
                kfree(kargs);
                return -1;
            }
        }
    }

    gui_destroy_windows_by_pid((uint32_t)current_task);

    task_t* cur = &tasks[current_task];
    uint32_t* pd = cur->page_directory;

    if (pd != kernel_page_directory && pd != NULL) {
        free_user_page_tables(pd, 1);
    } else {
        pd = (uint32_t*)pmm_alloc_page();
        if (!pd) {
            kfree(elf_buf);
            kfree(kargs);
            return -1;
        }
        for (int i = 0; i < 1024; i++) pd[i] = kernel_page_directory[i];
        cur->page_directory = pd;
    }

    uint32_t max_vaddr = 0;
    for (int i = 0; i < header->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD) {
            uint32_t vaddr = phdr[i].p_vaddr;
            uint32_t memsz = phdr[i].p_memsz;
            uint32_t filesz = phdr[i].p_filesz;
            uint32_t offset = phdr[i].p_offset;

            uint32_t start_page = vaddr & 0xFFFFF000;
            uint32_t end_page = (vaddr + memsz + 4095) & 0xFFFFF000;

            for (uint32_t page = start_page; page < end_page; page += 4096) {
                void* phys = pmm_alloc_page();
                if (!phys) {
                    kfree(elf_buf);
                    kfree(kargs);
                    return -1;
                }
                for (int k = 0; k < 1024; k++) ((uint32_t*)phys)[k] = 0;
                if (map_page_pd(pd, page, (uint32_t)phys, 0x07) < 0) {
                    pmm_free_page(phys);
                    kfree(elf_buf);
                    kfree(kargs);
                    return -1;
                }
            }

            uint32_t eflags = irq_save_disable();
            uint32_t old_cr3;
            __asm__ volatile("mov %%cr3, %0" : "=r"(old_cr3));
            __asm__ volatile("mov %0, %%cr3" :: "r"(pd));

            uint8_t* dest = (uint8_t*)vaddr;
            uint8_t* src = elf_buf + offset;
            for (uint32_t j = 0; j < filesz; j++) dest[j] = src[j];
            for (uint32_t j = filesz; j < memsz; j++) dest[j] = 0;

            __asm__ volatile("mov %0, %%cr3" :: "r"(old_cr3));
            irq_restore(eflags);

            if (vaddr + memsz > max_vaddr) max_vaddr = vaddr + memsz;
        }
    }

    uint32_t ustack_virt = 0x7FF0000;
    uint32_t* ustack = (uint32_t*)pmm_alloc_page();
    if (!ustack) {
        kfree(elf_buf);
        kfree(kargs);
        return -1;
    }
    for (int k = 0; k < 1024; k++) ustack[k] = 0;
    if (map_page_pd(pd, ustack_virt, (uint32_t)ustack, 0x07) < 0) {
        pmm_free_page(ustack);
        kfree(elf_buf);
        kfree(kargs);
        return -1;
    }
    cur->user_stack = (void*)ustack;
    cur->prog_break = (max_vaddr + 4095) & 0xFFFFF000;

    uint32_t user_esp = build_user_stack_args(ustack, ustack_virt, argc, kargs);
    kfree(kargs);

    __asm__ volatile("mov %0, %%cr3" :: "r"(pd));

    uint32_t entry = header->e_entry;
    kfree(elf_buf);

    set_kernel_stack(cur->kernel_esp);

    extern void switch_to_user_mode(uint32_t entry_point, uint32_t stack_top);
    switch_to_user_mode(entry, user_esp);

    return 0;
}

int sys_spawn(const char* path, char* const argv[]) {
    if (!path) return -1;

    char resolved_path[128];
    if (!resolve_binary_path(path, resolved_path, sizeof(resolved_path))) {
        return -1;
    }

    char (*kargs)[MAX_EXEC_ARG_LEN] = (char (*)[MAX_EXEC_ARG_LEN])kmalloc(MAX_EXEC_ARGS * MAX_EXEC_ARG_LEN);
    if (!kargs) return -1;
    int argc = copy_user_argv(resolved_path, argv, kargs);
    if (argc < 0) {
        kfree(kargs);
        return -1;
    }

    uint8_t* elf_buf = NULL;
    uint32_t elf_size = 0;
    if (!fs_load_file(resolved_path, &elf_buf, &elf_size)) {
        kfree(kargs);
        return -1;
    }

    int task_id = create_user_task_with_args(elf_buf, elf_size, argc, kargs);
    kfree(elf_buf);
    kfree(kargs);
    if (task_id != -1) {
        tasks[task_id].is_background = 1;
    }
    return task_id;
}

int sys_kill(int pid) {
    if (pid <= 0 || pid >= IDLE_TASK_ID) return -1;
    if (gui_is_compositor_task(pid)) return -1;
    if (tasks[pid].state == 0 || tasks[pid].state == 3) return -1;

    uint8_t caller_uid = get_active_uid();
    if (caller_uid != 0 && tasks[pid].uid != caller_uid) {
        return -1;
    }

    if (pid == current_task) {
        gui_destroy_windows_by_pid((uint32_t)pid);
        kill_current_task();
        return 0;
    }

    terminate_task(pid);
    gui_destroy_windows_by_pid((uint32_t)pid);
    wake_up(&exit_queue);
    return 0;
}

int edit_distance_is_one(const char* s1, const char* s2) {
    int len1 = 0; while (s1[len1]) len1++;
    int len2 = 0; while (s2[len2]) len2++;

    int diff = len1 - len2;
    if (diff < -1 || diff > 1) return 0; 

    int i = 0, j = 0, edits = 0;
    while (i < len1 && j < len2) {
        if (s1[i] != s2[j]) {
            if (edits == 1) return 0; 
            edits = 1;
            if (len1 > len2) i++; 
            else if (len1 < len2) j++; 
            else { i++; j++; }
        } else { i++; j++; }
    }
    if (i < len1 || j < len2) edits++;
    return (edits == 1);
}

/* Ultra-fast non-cryptographic hash (FNV-1a) */
uint32_t fnv1a_hash(const char* str) {
    uint32_t hash = 0x811c9dc5;
    while (*str) {
        hash ^= (unsigned char)*str++;
        hash *= 0x01000193;
    }
    return hash;
}

/* Convert the 32-bit hash to an 8-character hexadecimal string */
void hash_to_str(uint32_t hash, char* out_str) {
    const char* hex = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) {
        out_str[i] = hex[hash & 0xF];
        hash >>= 4;
    }
    out_str[8] = '\0';
}

/* [FIX ADDITION] Salt Generation */
void generate_salt(char* out_salt) {
    extern volatile uint32_t timer_ticks;
    uint32_t seed = timer_ticks ^ 0xDEADBEEF;
    const char* hex = "0123456789abcdef";
    for(int i=0; i<8; i++) {
        seed = (seed * 1103515245) + 12345; /* LCG PRNG */
        out_salt[i] = hex[(seed >> 16) & 0xF];
    }
    out_salt[8] = '\0';
}

void hash_password_salted(const char* password, const char* salt, char* out_hash_str) {
    char buffer[64];
    int salt_len = 0;
    while (salt[salt_len] && salt_len < 32) {
        buffer[salt_len] = salt[salt_len];
        salt_len++;
    }
    
    int i = 0;
    while (password[i] && (salt_len + i < 63)) {
        buffer[salt_len + i] = password[i];
        i++;
    }
    buffer[salt_len + i] = '\0';
    
    /* Key stretching (10,000 iterations) */
    uint32_t hash = fnv1a_hash(buffer);
    char temp_str[9];
    for (int it = 0; it < 10000; it++) {
        hash_to_str(hash, temp_str);
        hash ^= fnv1a_hash(temp_str);
    }
    hash_to_str(hash, out_hash_str);
}

/* [FIX MODIFICATION] Upgraded check_password supporting salts */
int check_password(const char* input_pass, const char* stored_str) {
    int has_salt = 0;
    for(int i=0; stored_str[i]; i++) {
        if (stored_str[i] == '$') { has_salt = i; break; }
    }
    
    if (has_salt) {
        char salt[16];
        for(int i=0; i<has_salt; i++) salt[i] = stored_str[i];
        salt[has_salt] = '\0';
        
        char computed_hash[9];
        hash_password_salted(input_pass, salt, computed_hash);
        
        return (strcmp(computed_hash, &stored_str[has_salt + 1]) == 0);
    } else {
        /* Backwards compatibility for old unsalted passwords */
        uint32_t hash = fnv1a_hash(input_pass);
        char hash_str[9];
        hash_to_str(hash, hash_str);
        return (strcmp(hash_str, stored_str) == 0);
    }
}

int get_user_info(const char* username, char* out_password, uint8_t* out_uid) {
    /* Temporary privilege elevation to ROOT (0) to read the passwd file */
    uint8_t old_uid = current_uid;
    uint8_t old_task_uid = 0;
    if (current_task > 0) {
        old_task_uid = tasks[current_task].uid;
        tasks[current_task].uid = 0;
    } else {
        current_uid = 0;
    }

    uint8_t* buf; uint32_t size;
    int loaded = fs_load_file("/passwd", &buf, &size);

    if (current_task > 0) {
        tasks[current_task].uid = old_task_uid;
    } else {
        current_uid = old_uid; /* Restore the original user's UID */
    }

    if (!loaded) {
        return 0;
    }
    
    uint32_t i = 0;
    while (i < size) {
        char u[32], p[32], id_str[8]; int ui=0, pi=0, idi=0;
        
        while(i < size && buf[i] != ':' && buf[i] != '\n') { if(ui<31) u[ui++] = buf[i]; i++; } u[ui] = '\0';
        if (i < size && buf[i] == ':') i++;
        while(i < size && buf[i] != ':' && buf[i] != '\n') { if(pi<31) p[pi++] = buf[i]; i++; } p[pi] = '\0';
        if (i < size && buf[i] == ':') i++;
        while(i < size && buf[i] != '\n') { if(idi<7) id_str[idi++] = buf[i]; i++; } id_str[idi] = '\0';
        if (i < size && buf[i] == '\n') i++;

        if (ui == 0) continue;

        if (strcmp(u, username) == 0) {
            custom_strcpy(out_password, p);
            int uid = 0; for(int k=0; k<idi; k++) uid = uid*10 + (id_str[k]-'0');
            *out_uid = (uint8_t)uid;
            kfree(buf); return 1;
        }
    }
    kfree(buf); return 0;
}

/* --- NANO LIGHT WITH SCROLLING AND DYNAMIC RESOLUTION --- */
#define NANO_MAX_LINES 1024
#define NANO_MAX_COLS  128  /* Supports wide displays */
char edit_lines[NANO_MAX_LINES][NANO_MAX_COLS];
int edit_lens[NANO_MAX_LINES];
int edit_cx = 0;
int edit_cy = 0;
int scroll_y = 0;
static int num_lines = 1;
static int is_modified = 0;
static char nano_status_msg[128] = "";
static int nano_prev_lens[64];
static int nano_full_redraw = 1;

/* Expose graphics engine dimensions */
extern uint32_t g_width, g_height;

static void nano_int_to_str(int val, char* buf) {
    if (val == 0) { buf[0] = '0'; buf[1] = '\0'; return; }
    char tmp[16];
    int ti = 0;
    while (val > 0) {
        tmp[ti++] = '0' + (val % 10);
        val /= 10;
    }
    int bi = 0;
    while (ti > 0) {
        buf[bi++] = tmp[--ti];
    }
    buf[bi] = '\0';
}

static void nano_set_status(const char* msg) {
    int i = 0;
    while (msg[i] && i < 127) {
        nano_status_msg[i] = msg[i];
        i++;
    }
    nano_status_msg[i] = '\0';
}

static void nano_set_save_status(uint32_t bytes, const char* fname) {
    char num_buf[16];
    nano_int_to_str(bytes, num_buf);
    int idx = 0;
    const char* prefix = "  [ Wrote ";
    while (*prefix) nano_status_msg[idx++] = *prefix++;
    int n = 0;
    while (num_buf[n]) nano_status_msg[idx++] = num_buf[n++];
    const char* mid = " bytes to '";
    while (*mid) nano_status_msg[idx++] = *mid++;
    int f = 0;
    while (fname[f] && idx < 100) nano_status_msg[idx++] = fname[f++];
    const char* suf = "' ]";
    while (*suf) nano_status_msg[idx++] = *suf++;
    nano_status_msg[idx] = '\0';
}

static void nano_draw_char(char c, int x, int y, uint32_t fg, uint32_t bg) {
    if (is_gui_mode && gui_terminal_window && gui_terminal_window->canvas) {
        surface_draw_char(gui_terminal_window->canvas,
                          gui_terminal_window->width,
                          gui_terminal_window->height,
                          c, x, y, fg, bg);
    } else {
        draw_char(c, (uint32_t)x, (uint32_t)y, fg, bg);
    }
}

static void nano_draw_string(const char* str, int x, int y, uint32_t fg, uint32_t bg) {
    int cx = x;
    while (*str) {
        nano_draw_char(*str++, cx, y, fg, bg);
        cx += 8;
    }
}

void draw_editor(const char* filename) {
    int term_cols = 80;
    int term_rows = 25;
    if (is_graphics_mode) {
        if (is_gui_mode && gui_terminal_window) {
            term_cols = gui_terminal_window->width / 8;
            term_rows = gui_terminal_window->height / 16;
        } else {
            term_cols = g_width / 8;
            term_rows = g_height / 16;
        }
    }
    int visible_lines = term_rows - 3;

    if (term_cols > NANO_MAX_COLS) term_cols = NANO_MAX_COLS;
    if (visible_lines > 60) visible_lines = 60;

    /* 1. Header */
    char header[129];
    for (int i = 0; i < term_cols; i++) header[i] = ' ';
    header[term_cols] = '\0';
    
    char* title = "  sOS Nano Light v3.2 -- File: ";
    int idx = 0;
    while (title[idx] && idx < term_cols) { header[idx] = title[idx]; idx++; }
    int f_idx = 0;
    while (filename[f_idx] && idx < term_cols - 16) { header[idx++] = filename[f_idx++]; }
    if (is_modified && idx < term_cols - 12) {
        char* mod_str = " [Modified]";
        int m_idx = 0;
        while (mod_str[m_idx] && idx < term_cols) { header[idx++] = mod_str[m_idx++]; }
    }

    /* 2. Status Line */
    char status[129];
    for (int i = 0; i < term_cols; i++) status[i] = ' ';
    status[term_cols] = '\0';
    
    if (nano_status_msg[0] != '\0') {
        int s_idx = 0;
        while (nano_status_msg[s_idx] && s_idx < term_cols) {
            status[s_idx] = nano_status_msg[s_idx];
            s_idx++;
        }
    } else {
        char pos_str[64];
        char num_buf[16];
        int p = 0;
        const char* p1 = "  [ Line ";
        while (*p1) pos_str[p++] = *p1++;
        nano_int_to_str(edit_cy + 1, num_buf);
        int ni = 0; while (num_buf[ni]) pos_str[p++] = num_buf[ni++];
        pos_str[p++] = '/';
        nano_int_to_str(num_lines, num_buf);
        ni = 0; while (num_buf[ni]) pos_str[p++] = num_buf[ni++];
        const char* p2 = ", Col ";
        while (*p2) pos_str[p++] = *p2++;
        nano_int_to_str(edit_cx + 1, num_buf);
        ni = 0; while (num_buf[ni]) pos_str[p++] = num_buf[ni++];
        pos_str[p++] = ' ';
        pos_str[p++] = ']';
        pos_str[p] = '\0';
        for (int i = 0; pos_str[i] && i < term_cols; i++) {
            status[i] = pos_str[i];
        }
    }

    /* 3. Footer */
    char footer[129];
    for (int i = 0; i < term_cols; i++) footer[i] = ' ';
    footer[term_cols] = '\0';
    char* f_text = "  ^S: Save   ^X: Quit   Tab: Indent   Home/End   (Arrows to Move)";
    int f_idx2 = 0;
    while (f_text[f_idx2] && f_idx2 < term_cols) { footer[f_idx2] = f_text[f_idx2]; f_idx2++; }

    /* 4. Graphical Rendering Mode */
    if (is_graphics_mode) {
        uint32_t bg_normal = 0x00000000; /* Black */
        uint32_t fg_normal = 0x00FFFFFF; /* White */
        uint32_t bg_invert = 0x00AAAAAA; /* Gray */
        uint32_t fg_invert = 0x00000000; /* Black */

        /* Draw Header */
        nano_draw_string(header, 0, 0, fg_invert, bg_invert);

        /* Draw Editing Area */
        for (int l = 0; l < visible_lines; l++) {
            int line_idx = scroll_y + l;
            int cur_len = (line_idx < num_lines) ? edit_lens[line_idx] : 0;
            if (cur_len > term_cols) cur_len = term_cols;

            int clear_to = nano_full_redraw ? term_cols : nano_prev_lens[l];
            if (clear_to < cur_len) clear_to = cur_len;
            if (clear_to > term_cols) clear_to = term_cols;

            for (int c = 0; c < clear_to; c++) {
                char char_to_draw = (c < cur_len) ? edit_lines[line_idx][c] : ' ';
                nano_draw_char(char_to_draw, c * 8, (l + 1) * 16, fg_normal, bg_normal);
            }
            nano_prev_lens[l] = cur_len;
        }

        /* Draw Status Line (Yellow on Dark Gray) */
        nano_draw_string(status, 0, (term_rows - 2) * 16, 0x00FFFF55, 0x00222222);

        /* Draw Footer */
        nano_draw_string(footer, 0, (term_rows - 1) * 16, fg_invert, bg_invert);

        /* Draw Software Block Cursor */
        if (edit_cy >= scroll_y && edit_cy < scroll_y + visible_lines) {
            char char_under_cursor = ' ';
            if (edit_cx < edit_lens[edit_cy]) {
                char_under_cursor = edit_lines[edit_cy][edit_cx];
            }
            nano_draw_char(char_under_cursor, edit_cx * 8, ((edit_cy - scroll_y) + 1) * 16, bg_normal, fg_normal);
        }

        if (is_gui_mode) {
            if (gui_terminal_window) {
                gui_mark_window_dirty(gui_terminal_window, 0, 0,
                                      gui_terminal_window->width, gui_terminal_window->height);
            } else {
                gui_mark_dirty(1);
            }
        } else {
            swap_buffers();
        }
        nano_full_redraw = 0;
    } 
    /* 5. Fallback Legacy VGA Mode */
    else {
        uint16_t* vmem = (uint16_t*)0xB8000;
        for (int i = 0; i < 80; i++) vmem[i] = (uint16_t)header[i] | 0x7000;

        for (int l = 0; l < visible_lines; l++) {
            int line_idx = scroll_y + l;
            int cur_len = (line_idx < num_lines) ? edit_lens[line_idx] : 0;
            for (int c = 0; c < 80; c++) {
                char char_to_draw = (c < cur_len) ? edit_lines[line_idx][c] : ' ';
                vmem[(l + 1) * 80 + c] = (uint16_t)char_to_draw | 0x0F00;
            }
        }

        for (int i = 0; i < 80; i++) vmem[(term_rows - 2) * 80 + i] = (uint16_t)status[i] | 0x0E00;
        for (int i = 0; i < 80; i++) vmem[(term_rows - 1) * 80 + i] = (uint16_t)footer[i] | 0x7000;

        extern void update_cursor(int, int);
        update_cursor(edit_cx, (edit_cy - scroll_y) + 1);
    }
}

void run_nano(const char* filename) {
    int term_cols = 80;
    int term_rows = 25;
    if (is_graphics_mode) {
        if (is_gui_mode && gui_terminal_window) {
            term_cols = gui_terminal_window->width / 8;
            term_rows = gui_terminal_window->height / 16;
        } else {
            term_cols = g_width / 8;
            term_rows = g_height / 16;
        }
    }
    if (term_cols > NANO_MAX_COLS) term_cols = NANO_MAX_COLS;
    int visible_lines = term_rows - 3;
    if (visible_lines > 60) visible_lines = 60;

    /* Initialize editor memory */
    for (int l = 0; l < NANO_MAX_LINES; l++) {
        edit_lines[l][0] = '\0';
        edit_lens[l] = 0;
    }
    for (int i = 0; i < 64; i++) nano_prev_lens[i] = term_cols;
    
    edit_cx = 0;
    edit_cy = 0;
    scroll_y = 0;
    num_lines = 1;
    is_modified = 0;
    nano_status_msg[0] = '\0';
    nano_full_redraw = 1;

    kbd_buf_clear();
    clear_terminal();

    /* Load from piped/redirected stdin if active, otherwise load file from disk */
    uint8_t* buf = NULL;
    uint32_t size = 0;
    file_descriptor_t* stdin_fd = (current_task >= 0) ? &tasks[current_task].open_files[0] : NULL;
    if (stdin_fd && stdin_fd->is_used && stdin_fd->node != NULL && stdin_fd->node != vfs_get_tty_node()) {
        uint8_t* pipe_buf = (uint8_t*)kmalloc(4096);
        if (pipe_buf) {
            int l = 0, c = 0;
            int r;
            int total_read = 0;
            while ((r = vfs_read(stdin_fd->node, stdin_fd->offset, 4096, pipe_buf)) > 0) {
                if (stdin_fd->node->type == VFS_FILE) {
                    stdin_fd->offset += (uint32_t)r;
                }
                total_read += r;
                for (int i = 0; i < r && l < NANO_MAX_LINES; i++) {
                    if (pipe_buf[i] == '\n') {
                        edit_lines[l][c] = '\0';
                        edit_lens[l] = c;
                        l++;
                        c = 0;
                        if (l < NANO_MAX_LINES) {
                            edit_lines[l][0] = '\0';
                            edit_lens[l] = 0;
                        }
                    } else if (pipe_buf[i] == '\r') {
                        /* Skip carriage returns */
                    } else if (pipe_buf[i] == '\033') {
                        while (i + 1 < r && pipe_buf[i] != 'm') i++;
                    } else {
                        if (c < NANO_MAX_COLS - 1) {
                            edit_lines[l][c++] = (char)pipe_buf[i];
                        }
                    }
                }
            }
            if (l < NANO_MAX_LINES) {
                edit_lines[l][c] = '\0';
                edit_lens[l] = c;
                num_lines = (l > 0 && c == 0) ? l : (l + 1);
            } else {
                num_lines = NANO_MAX_LINES;
            }
            if (total_read > 0) {
                is_modified = 1;
            }
            kfree(pipe_buf);
            nano_set_status("  [ Read from pipe/stdin ]");
        }
    } else if (fs_load_file(filename, &buf, &size)) {
        int l = 0, c = 0;
        for (uint32_t i = 0; i < size && l < NANO_MAX_LINES; i++) {
            if (buf[i] == '\n') {
                edit_lines[l][c] = '\0';
                edit_lens[l] = c;
                l++;
                c = 0;
                if (l < NANO_MAX_LINES) {
                    edit_lines[l][0] = '\0';
                    edit_lens[l] = 0;
                }
            } else if (buf[i] == '\r') {
                /* Skip carriage returns */
            } else {
                if (c < NANO_MAX_COLS - 1) {
                    edit_lines[l][c++] = buf[i];
                }
            }
        }
        if (l < NANO_MAX_LINES) {
            edit_lines[l][c] = '\0';
            edit_lens[l] = c;
            num_lines = l + 1;
        } else {
            num_lines = NANO_MAX_LINES;
        }
        kfree(buf);
    } else if (fs_error == FS_ERR_PERMISSION) {
        kprintf("Error: Permission denied.\n");
        return;
    } else {
        num_lines = 1;
        edit_lens[0] = 0;
        edit_lines[0][0] = '\0';
        nano_set_status("  [ New File ]");
    }

    while (1) {
        draw_editor(filename);
        char c = wait_key();
        if (c == 0 && gui_logout_requested) {
            break;
        }

        if (c == 24) { /* Ctrl+X: Quit */
            if (is_modified) {
                nano_set_status("  Save modified buffer? (Y=Yes, N=No, Any other=Cancel)");
                draw_editor(filename);
                char confirm = wait_key();
                if (confirm == 'y' || confirm == 'Y') {
                    uint32_t required_size = 0;
                    for (int l = 0; l < num_lines; l++) required_size += edit_lens[l] + 1;
                    char* out_buf = (char*)kmalloc(required_size + 1);
                    if (out_buf) {
                        int out_idx = 0;
                        for (int l = 0; l < num_lines; l++) {
                            for (int col = 0; col < edit_lens[l]; col++) out_buf[out_idx++] = edit_lines[l][col];
                            out_buf[out_idx++] = '\n';
                        }
                        out_buf[out_idx] = '\0';
                        extern int fs_write_bin(const char*, uint8_t*, uint32_t);
                        fs_write_bin(filename, (uint8_t*)out_buf, out_idx);
                        kfree(out_buf);
                    }
                    break;
                } else if (confirm == 'n' || confirm == 'N') {
                    break;
                } else {
                    nano_set_status("  [ Cancelled ]");
                    nano_full_redraw = 1;
                    continue;
                }
            }
            break;
        }
        else if (c == 19) { /* Ctrl+S: Save */
            uint32_t required_size = 0;
            for (int l = 0; l < num_lines; l++) required_size += edit_lens[l] + 1;
            char* out_buf = (char*)kmalloc(required_size + 1);
            if (out_buf) {
                int out_idx = 0;
                for (int l = 0; l < num_lines; l++) {
                    for (int col = 0; col < edit_lens[l]; col++) out_buf[out_idx++] = edit_lines[l][col];
                    out_buf[out_idx++] = '\n';
                }
                out_buf[out_idx] = '\0';

                extern int fs_write_bin(const char*, uint8_t*, uint32_t);
                if (fs_write_bin(filename, (uint8_t*)out_buf, out_idx)) {
                    is_modified = 0;
                    nano_set_save_status(out_idx, filename);
                } else {
                    nano_set_status("  [ Error: Failed to write file! ]");
                }
                kfree(out_buf);
            } else {
                nano_set_status("  [ Error: Out of memory! ]");
            }
            nano_full_redraw = 1;
        }
        else if (c == 17) { /* Up Arrow */
            if (edit_cy > 0) {
                edit_cy--;
                if (edit_cy < scroll_y) { scroll_y = edit_cy; nano_full_redraw = 1; }
                if (edit_cx > edit_lens[edit_cy]) edit_cx = edit_lens[edit_cy];
            }
        }
        else if (c == 18) { /* Down Arrow */
            if (edit_cy < num_lines - 1) {
                edit_cy++;
                if (edit_cy >= scroll_y + visible_lines) { scroll_y++; nano_full_redraw = 1; }
                if (edit_cx > edit_lens[edit_cy]) edit_cx = edit_lens[edit_cy];
            }
        }
        else if (c == 20) { /* Left Arrow */
            if (edit_cx > 0) {
                edit_cx--;
            } else if (edit_cy > 0) {
                edit_cy--;
                if (edit_cy < scroll_y) { scroll_y = edit_cy; nano_full_redraw = 1; }
                edit_cx = edit_lens[edit_cy];
            }
        }
        else if (c == 21) { /* Right Arrow */
            if (edit_cx < edit_lens[edit_cy]) {
                edit_cx++;
            } else if (edit_cy < num_lines - 1) {
                edit_cy++;
                if (edit_cy >= scroll_y + visible_lines) { scroll_y++; nano_full_redraw = 1; }
                edit_cx = 0;
            }
        }
        else if (c == 1) { /* Home / Ctrl+A */
            edit_cx = 0;
        }
        else if (c == 5) { /* End / Ctrl+E */
            edit_cx = edit_lens[edit_cy];
        }
        else if (c == 25) { /* Page Up */
            edit_cy -= visible_lines;
            if (edit_cy < 0) edit_cy = 0;
            scroll_y -= visible_lines;
            if (scroll_y < 0) scroll_y = 0;
            if (edit_cx > edit_lens[edit_cy]) edit_cx = edit_lens[edit_cy];
            nano_full_redraw = 1;
        }
        else if (c == 26) { /* Page Down */
            edit_cy += visible_lines;
            if (edit_cy >= num_lines) edit_cy = num_lines - 1;
            scroll_y += visible_lines;
            if (scroll_y > num_lines - visible_lines) {
                scroll_y = (num_lines > visible_lines) ? num_lines - visible_lines : 0;
            }
            if (edit_cx > edit_lens[edit_cy]) edit_cx = edit_lens[edit_cy];
            nano_full_redraw = 1;
        }
        else if (c == '\n' || c == '\r') { /* Enter */
            if (num_lines < NANO_MAX_LINES) {
                for (int l = num_lines; l > edit_cy + 1; l--) {
                    for (int col = 0; col < edit_lens[l - 1] + 1; col++) {
                        edit_lines[l][col] = edit_lines[l - 1][col];
                    }
                    edit_lens[l] = edit_lens[l - 1];
                }
                int remaining = edit_lens[edit_cy] - edit_cx;
                for (int col = 0; col < remaining; col++) {
                    edit_lines[edit_cy + 1][col] = edit_lines[edit_cy][edit_cx + col];
                }
                edit_lines[edit_cy + 1][remaining] = '\0';
                edit_lens[edit_cy + 1] = remaining;

                edit_lines[edit_cy][edit_cx] = '\0';
                edit_lens[edit_cy] = edit_cx;

                num_lines++;
                edit_cy++;
                if (edit_cy >= scroll_y + visible_lines) scroll_y++;
                edit_cx = 0;
                is_modified = 1;
                nano_status_msg[0] = '\0';
                nano_full_redraw = 1;
            }
        }
        else if (c == '\b') { /* Backspace */
            if (edit_cx > 0) {
                for (int col = edit_cx - 1; col < edit_lens[edit_cy]; col++) {
                    edit_lines[edit_cy][col] = edit_lines[edit_cy][col + 1];
                }
                edit_cx--;
                edit_lens[edit_cy]--;
                edit_lines[edit_cy][edit_lens[edit_cy]] = '\0';
                is_modified = 1;
                nano_status_msg[0] = '\0';
            } else if (edit_cy > 0) {
                int prev_len = edit_lens[edit_cy - 1];
                int curr_len = edit_lens[edit_cy];
                if (prev_len + curr_len < NANO_MAX_COLS - 1) {
                    for (int col = 0; col < curr_len; col++) {
                        edit_lines[edit_cy - 1][prev_len + col] = edit_lines[edit_cy][col];
                    }
                    edit_lens[edit_cy - 1] += curr_len;
                    edit_lines[edit_cy - 1][edit_lens[edit_cy - 1]] = '\0';

                    for (int l = edit_cy; l < num_lines - 1; l++) {
                        for (int col = 0; col < edit_lens[l + 1] + 1; col++) {
                            edit_lines[l][col] = edit_lines[l + 1][col];
                        }
                        edit_lens[l] = edit_lens[l + 1];
                    }
                    num_lines--;
                    edit_cy--;
                    if (edit_cy < scroll_y) scroll_y = edit_cy;
                    edit_cx = prev_len;
                    is_modified = 1;
                    nano_status_msg[0] = '\0';
                    nano_full_redraw = 1;
                }
            }
        }
        else if (c == 127) { /* Delete Key */
            if (edit_cx < edit_lens[edit_cy]) {
                for (int col = edit_cx; col < edit_lens[edit_cy]; col++) {
                    edit_lines[edit_cy][col] = edit_lines[edit_cy][col + 1];
                }
                edit_lens[edit_cy]--;
                edit_lines[edit_cy][edit_lens[edit_cy]] = '\0';
                is_modified = 1;
                nano_status_msg[0] = '\0';
            } else if (edit_cy < num_lines - 1) {
                int curr_len = edit_lens[edit_cy];
                int next_len = edit_lens[edit_cy + 1];
                if (curr_len + next_len < NANO_MAX_COLS - 1) {
                    for (int col = 0; col < next_len; col++) {
                        edit_lines[edit_cy][curr_len + col] = edit_lines[edit_cy + 1][col];
                    }
                    edit_lens[edit_cy] += next_len;
                    edit_lines[edit_cy][edit_lens[edit_cy]] = '\0';

                    for (int l = edit_cy + 1; l < num_lines - 1; l++) {
                        for (int col = 0; col < edit_lens[l + 1] + 1; col++) {
                            edit_lines[l][col] = edit_lines[l + 1][col];
                        }
                        edit_lens[l] = edit_lens[l + 1];
                    }
                    num_lines--;
                    is_modified = 1;
                    nano_status_msg[0] = '\0';
                    nano_full_redraw = 1;
                }
            }
        }
        else if (c == '\t') { /* Tabulation */
            int spaces = 4 - (edit_cx % 4);
            if (edit_lens[edit_cy] + spaces < term_cols - 1 && edit_lens[edit_cy] + spaces < NANO_MAX_COLS - 1) {
                for (int s = 0; s < spaces; s++) {
                    for (int col = edit_lens[edit_cy]; col > edit_cx; col--) {
                        edit_lines[edit_cy][col] = edit_lines[edit_cy][col - 1];
                    }
                    edit_lines[edit_cy][edit_cx] = ' ';
                    edit_cx++;
                    edit_lens[edit_cy]++;
                }
                edit_lines[edit_cy][edit_lens[edit_cy]] = '\0';
                is_modified = 1;
                nano_status_msg[0] = '\0';
            }
        }
        else if (c >= 32 && c <= 126) { /* Regular typing */
            if (edit_lens[edit_cy] < term_cols - 1 && edit_lens[edit_cy] < NANO_MAX_COLS - 1) {
                for (int col = edit_lens[edit_cy]; col > edit_cx; col--) {
                    edit_lines[edit_cy][col] = edit_lines[edit_cy][col - 1];
                }
                edit_lines[edit_cy][edit_cx] = c;
                edit_cx++;
                edit_lens[edit_cy]++;
                edit_lines[edit_cy][edit_lens[edit_cy]] = '\0';
                is_modified = 1;
                nano_status_msg[0] = '\0';
            }
        }
    }
    clear_terminal(); 
}

/* PASSWORD OVERWRITTING */

int update_user_password(const char* target_user, const char* new_hash_str) {
    uint8_t* buf; uint32_t size;
    /* Temporary privilege elevation to Root to modify the passwd file */
    uint8_t old_uid = current_uid;
    current_uid = 0;
    
    if (!fs_load_file("/passwd", &buf, &size)) {
        current_uid = old_uid;
        return 0;
    }
    
    /* Allocation of a temporary buffer with extra margin */
    uint8_t* new_buf = (uint8_t*)kmalloc(size + 64);
    uint32_t new_size = 0;
    uint32_t offset = 0;
    int found = 0;
    
    while (offset < size) {
        uint32_t line_start = offset;
        char u[32], p[32], id_str[8]; int ui=0, pi=0, idi=0;
        while(offset < size && buf[offset] != ':' && buf[offset] != '\n') { if(ui<31) u[ui++] = buf[offset]; offset++; } u[ui] = '\0';
        if (offset < size && buf[offset] == ':') offset++;
        while(offset < size && buf[offset] != ':' && buf[offset] != '\n') { if(pi<31) p[pi++] = buf[offset]; offset++; } p[pi] = '\0';
        if (offset < size && buf[offset] == ':') offset++;
        while(offset < size && buf[offset] != '\n') { if(idi<7) id_str[idi++] = buf[offset]; offset++; } id_str[idi] = '\0';
        if (offset < size && buf[offset] == '\n') offset++;
        uint32_t line_end = offset;
        
        if (ui == 0) continue;
        (void)p;
        
        if (strcmp(u, target_user) == 0) {
            found = 1;
            /* Rewrite this user's line with the new hash */
            char new_line[128];
            int nl_len = 0;
            char* u_ptr = u; while(*u_ptr) new_line[nl_len++] = *u_ptr++;
            new_line[nl_len++] = ':';
            const char* h_ptr = new_hash_str; while(*h_ptr) new_line[nl_len++] = *h_ptr++;
            new_line[nl_len++] = ':';
            char* id_ptr = id_str; while(*id_ptr) new_line[nl_len++] = *id_ptr++;
            new_line[nl_len++] = '\n';
            
            for(int k = 0; k < nl_len; k++) {
                new_buf[new_size++] = new_line[k];
            }
        } else {
            /* Copy other users' lines untouched */
            for(uint32_t k = line_start; k < line_end; k++) {
                new_buf[new_size++] = buf[k];
            }
        }
    }
    new_buf[new_size] = '\0';
    
    if (found) {
        fs_write("/passwd", (const char*)new_buf);
    }
    
    kfree(buf);
    kfree(new_buf);
    current_uid = old_uid;
    return found;
}

/* Display an offset/address in 4 hexadecimal digits (e.g., 0010) */
void print_hex_offset(uint32_t offset) {
    const char* hex_chars = "0123456789abcdef";
    char buf[5];
    buf[0] = hex_chars[(offset >> 12) & 0xF];
    buf[1] = hex_chars[(offset >> 8) & 0xF];
    buf[2] = hex_chars[(offset >> 4) & 0xF];
    buf[3] = hex_chars[offset & 0xF];
    buf[4] = '\0';
    kprintf("%s", buf);
}

/* Display a byte in 2 hexadecimal digits (e.g., 0a) */
void print_hex_byte(uint8_t b) {
    const char* hex_chars = "0123456789abcdef";
    char buf[3];
    buf[0] = hex_chars[(b >> 4) & 0xF];
    buf[1] = hex_chars[b & 0xF];
    buf[2] = '\0';
    kprintf("%s", buf);
}

/* Main function of the hex editor (hexdump) */
void run_hexdump(const char* filename) {
    uint8_t* file_buf = NULL;
    uint32_t file_size = 0;
    
    if (!fs_load_file(filename, &file_buf, &file_size)) {
        if (fs_error == FS_ERR_PERMISSION) {
            kprintf("Error: Permission denied.\n");
        } else {
            kprintf("Error: '%s': No such file\n", filename);
        }
        return;
    }

    if (file_size == 0) {
        kprintf("[Empty file]\n");
        kfree(file_buf);
        return;
    }

    for (uint32_t i = 0; i < file_size; i += 16) {
        /* 1. Address/offset display */
        print_hex_offset(i);
        kprintf(":  ");

        /* 2. Hexadecimal byte display */
        for (uint32_t j = 0; j < 16; j++) {
            if (i + j < file_size) {
                print_hex_byte(file_buf[i + j]);
                kprintf(" ");
            } else {
                /* Padding spaces in case of early end of file */
                kprintf("   "); 
            }
            
            /* Extra separation space in the middle of the block (after 8 bytes) */
            if (j == 7) {
                kprintf(" ");
            }
        }

        kprintf(" |");

        /* 3. Readable ASCII representation display */
        for (uint32_t j = 0; j < 16; j++) {
            if (i + j < file_size) {
                uint8_t c = file_buf[i + j];
                /* Standard printable ASCII characters */
                if (c >= 32 && c <= 126) {
                    kprintf("%c", c);
                } else {
                    kprintf(".");
                }
            }
        }
        kprintf("|\n");
    }

    kfree(file_buf);
}

/* --- INSERT THESE FUNCTIONS DIRECTLY ABOVE execute_command() --- */

void bin_to_hex(const uint8_t* bin, size_t len, char* hex_out) {
    const char* hex_chars = "0123456789abcdef";
    for(size_t i = 0; i < len; i++) {
        hex_out[i * 2] = hex_chars[(bin[i] >> 4) & 0x0F];
        hex_out[i * 2 + 1] = hex_chars[bin[i] & 0x0F];
    }
    hex_out[len * 2] = '\0';
}

/* Reusable HTTP Downloader extracted from wget */
int http_get(const char* host, uint16_t port, const char* path, uint8_t** out_data, uint32_t* out_len) {
    if (!e1000_installed) return 0;
    uint8_t target_ip[4];
    extern int net_gethostbyname(const char*, uint8_t*);
    if (!net_gethostbyname(host, target_ip)) return 0;
    
    extern int net_alloc_socket(int);
    int sock_idx = net_alloc_socket(2); /* TCP */
    if (sock_idx == -1) return 0;
    
    extern socket_t sockets[];
    /* Randomize local port slightly to prevent TIME_WAIT TCP conflicts on consecutive requests */
    sockets[sock_idx].local_port = 55555 + (timer_ticks % 10000); 
    for(int k=0; k<4; k++) sockets[sock_idx].remote_ip[k] = target_ip[k];
    sockets[sock_idx].remote_port = port; /* Direct port assignment */
    sockets[sock_idx].seq_num = timer_ticks * 100;
    sockets[sock_idx].ack_num = 0;
    sockets[sock_idx].tcp_state = 1; /* TCP_SYN_SENT */
    
    extern void net_send_tcp_raw(int, uint8_t, uint8_t*, uint16_t);
    net_send_tcp_raw(sock_idx, 0x02, NULL, 0); /* Send SYN */
    
    __asm__ volatile("sti");
    uint32_t start = timer_ticks;
    while(sockets[sock_idx].tcp_state != 2) { /* 2 = TCP_ESTABLISHED */
        if (timer_ticks > start + 500) { sockets[sock_idx].is_used = 0; return 0; }
        __asm__ volatile("hlt");
    }
    
    char request[512];
    int r_idx = 0;
    int r_max = (int)sizeof(request) - 1;
    const char* p1 = "GET "; while(*p1 && r_idx < r_max) request[r_idx++] = *p1++;
    const char* p2 = path; while(*p2 && r_idx < r_max) request[r_idx++] = *p2++;
    const char* p3 = " HTTP/1.0\r\nHost: "; while(*p3 && r_idx < r_max) request[r_idx++] = *p3++;
    const char* p4 = host; while(*p4 && r_idx < r_max) request[r_idx++] = *p4++;
    const char* p5 = "\r\nConnection: close\r\n\r\n"; while(*p5 && r_idx < r_max) request[r_idx++] = *p5++;
    request[r_idx] = '\0';
    
    net_send_tcp_raw(sock_idx, 0x18, (uint8_t*)request, r_idx);
    sockets[sock_idx].seq_num += r_idx;
    
    uint32_t MAX_DL_SIZE = 1024 * 1024; /* 1 MB limit */
    uint8_t* http_data = (uint8_t*)kmalloc(MAX_DL_SIZE); 
    if (!http_data) {
        sockets[sock_idx].is_used = 0;
        return 0;
    }
    uint32_t http_len = 0;
    int conn_closed = 0;
    start = timer_ticks;
    
    while(timer_ticks < start + 500 && !conn_closed) {
        __asm__ volatile("cli");
        if (sockets[sock_idx].rx_ready) {
            uint32_t old_len = sockets[sock_idx].rx_len;
            for(uint32_t j=0; j<sockets[sock_idx].rx_len; j++) {
                if(http_len < MAX_DL_SIZE) http_data[http_len++] = sockets[sock_idx].rx_buffer[j];
            }
            sockets[sock_idx].rx_len = 0;
            sockets[sock_idx].rx_ready = 0;
            
            /* If the receive window got tight, send a Window Update ACK */
            if (old_len >= SOCK_BUF_SIZE - 4096 && sockets[sock_idx].tcp_state == 2) {
                net_send_tcp_raw(sock_idx, 0x10, NULL, 0);
            }
            start = timer_ticks;
        }
        if (sockets[sock_idx].tcp_state == 0 && !sockets[sock_idx].rx_ready) {
            conn_closed = 1;
            __asm__ volatile("sti");
        } else {
            __asm__ volatile("sti; hlt");
        }
    }
    sockets[sock_idx].is_used = 0;
    
    /* Ensure the buffer is at least 4 bytes long to prevent integer underflow
       when evaluating (http_len - 3) in the loop condition below. */
    if (http_len < 4) { kfree(http_data); return 0; }
    
    /* Validate HTTP response status: must be 200 OK */
    if (http_len >= 12 && http_data[0] == 'H' && http_data[1] == 'T' && http_data[2] == 'T' && http_data[3] == 'P') {
        uint32_t sp = 0;
        while (sp < http_len && http_data[sp] != ' ') sp++;
        while (sp < http_len && http_data[sp] == ' ') sp++;
        if (sp + 2 < http_len) {
            int code = (http_data[sp] - '0') * 100 + (http_data[sp + 1] - '0') * 10 + (http_data[sp + 2] - '0');
            if (code != 200) {
                kfree(http_data);
                return 0;
            }
        }
    }
    
    uint32_t payload_start = 0;
    for(uint32_t i=0; i < http_len - 3; i++) {
        if(http_data[i] == '\r' && http_data[i+1] == '\n' && 
           http_data[i+2] == '\r' && http_data[i+3] == '\n') {
            payload_start = i + 4;
            break;
        }
    }
    
    if (payload_start == 0) { kfree(http_data); return 0; }
    
    uint32_t file_size = http_len - payload_start;
    /* Allocate exact size, copy payload, and free the massive buffer! */
    uint8_t* clean_buf = (uint8_t*)kmalloc(file_size ? file_size : 1);
    if (!clean_buf) {
        kfree(http_data);
        return 0;
    }
    for(uint32_t i=0; i<file_size; i++) clean_buf[i] = http_data[payload_start + i];
    
    kfree(http_data);
    *out_data = clean_buf;
    *out_len = file_size;
    return 1;
}

static int shell_dup_fd(int fd) {
    for (int i = 3; i < MAX_OPEN_FILES; i++) {
        if (!tasks[current_task].open_files[i].is_used) {
            if ((int)syscall_handler(21, (uint32_t)fd, (uint32_t)i, 0, NULL) >= 0) {
                return i;
            }
            return -1;
        }
    }
    return -1;
}

static void util_print_aligned_str(const char* str, int width) {
    kprintf("%s", str);
    int len = 0;
    while (str[len]) len++;
    for (int i = len; i < width; i++) kputc(' ');
}

static void util_print_right_aligned_num(uint32_t val, int width) {
    char buf[16];
    int len = 0;
    if (val == 0) {
        buf[len++] = '0';
    } else {
        char temp[16];
        int tlen = 0;
        uint32_t v = val;
        while (v > 0) {
            temp[tlen++] = '0' + (v % 10);
            v /= 10;
        }
        for (int i = tlen - 1; i >= 0; i--) buf[len++] = temp[i];
    }
    buf[len] = '\0';
    for (int i = len; i < width; i++) kputc(' ');
    kprintf("%s", buf);
}

static void util_print_right_aligned_str(const char* str, int width) {
    int len = 0;
    while (str[len]) len++;
    for (int i = len; i < width; i++) kputc(' ');
    kprintf("%s", str);
}

static void util_format_human_size(uint32_t kb, char* out) {
    if (kb < 1024) {
        char temp[16]; int tlen = 0; uint32_t v = kb;
        if (v == 0) temp[tlen++] = '0';
        else { while (v > 0) { temp[tlen++] = '0' + (v % 10); v /= 10; } }
        int idx = 0;
        for (int i = tlen - 1; i >= 0; i--) out[idx++] = temp[i];
        out[idx++] = 'K';
        out[idx] = '\0';
    } else if (kb < 1048576) {
        uint32_t mb = kb / 1024;
        uint32_t dec = ((kb % 1024) * 10) / 1024;
        char temp[16]; int tlen = 0; uint32_t v = mb;
        if (v == 0) temp[tlen++] = '0';
        else { while (v > 0) { temp[tlen++] = '0' + (v % 10); v /= 10; } }
        int idx = 0;
        for (int i = tlen - 1; i >= 0; i--) out[idx++] = temp[i];
        out[idx++] = '.';
        out[idx++] = '0' + dec;
        out[idx++] = 'M';
        out[idx] = '\0';
    } else {
        uint32_t gb = kb / 1048576;
        uint32_t dec = ((kb % 1048576) * 10) / 1048576;
        char temp[16]; int tlen = 0; uint32_t v = gb;
        if (v == 0) temp[tlen++] = '0';
        else { while (v > 0) { temp[tlen++] = '0' + (v % 10); v /= 10; } }
        int idx = 0;
        for (int i = tlen - 1; i >= 0; i--) out[idx++] = temp[i];
        out[idx++] = '.';
        out[idx++] = '0' + dec;
        out[idx++] = 'G';
        out[idx] = '\0';
    }
}

static void execute_command_with_redirection(char* stage_cmd, int is_bg);

static void launch_user_binary(const char* target_binary, int is_bg) {
    if (current_task != 0) {
        sys_execve(target_binary, NULL, NULL);
        kprintf("Error: Failed to exec '%s'.\n", target_binary);
        kill_current_task();
    } else {
        uint8_t* file_buf = NULL;
        uint32_t file_size = 0;
        if (fs_load_file(target_binary, &file_buf, &file_size)) {
            int task_id = create_user_task(file_buf, file_size);
            kfree(file_buf);
            if (task_id != -1) {
                tasks[task_id].is_background = is_bg;
                if (is_bg) {
                    kprintf("[Process %d launched in background]\n", task_id);
                } else {
                    fg_task = task_id;
                    sys_waitpid(task_id, NULL, 0);
                    fg_task = -1;
                }
            }
        }
    }
}

static void execute_single_command(const char* cmd_str, int is_bg) {
    /* Save a local copy of the command string so concurrent pipeline stages don't race */
    char raw_buf[256];
    char parse_buf[256];
    custom_strcpy(raw_buf, cmd_str);
    custom_strcpy(parse_buf, cmd_str);

    char* cmd = NULL;
    char* arg1 = NULL;
    char* arg2 = NULL;
    char* arg_rest = NULL; 
    char* p = parse_buf;

    while(*p == ' ') p++;
    if(*p) cmd = p;
    while(*p && *p != ' ') p++;
    if(*p) { *p = '\0'; p++; } 

    while(*p == ' ') p++;
    if(*p) arg1 = p;
    while(*p && *p != ' ') p++;
    
    if(*p) { 
        *p = '\0'; p++; 
        while(*p == ' ') p++;
        if(*p) {
            arg2 = p;
            arg_rest = p; 
        }
    }

    if (cmd == NULL) goto end_prompt;

    if (strcmp(cmd, "help") == 0) {
        kprintf("Available commands:\n");
        for (unsigned int i = 0; i < num_system_commands; i++) {
            if (i % 3 == 0) {
                kprintf("  ");
            }
            kprintf("%s", system_commands[i]);
            if ((i + 1) % 3 == 0 || i + 1 == num_system_commands) {
                kprintf("\n");
            } else {
                int len = 0;
                while (system_commands[i][len]) len++;
                for (int s = len; s < 12; s++) {
                    kputc(' ');
                }
            }
        }
    }
    else if (strcmp(cmd, "ifconfig") == 0) {
        if (!e1000_installed) {
            kprintf("No network interface detected.\n");
            goto end_prompt;
        }
        kprintf("e1000     Link encap: Ethernet  HWaddr ");
        
        /* Print MAC Address in hex format */
        const char* hex = "0123456789ABCDEF";
        for (int i = 0; i < 6; i++) {
            uint8_t m = e1000_mac[i];
            kputc(hex[m >> 4]); 
            kputc(hex[m & 0x0F]);
            if (i < 5) kputc(':');
        }
        kprintf("\n");
        
        /* Print IPv4 Configuration */
        kprintf("          inet addr: %d.%d.%d.%d  Mask: %d.%d.%d.%d\n",
                sOS_ip[0], sOS_ip[1], sOS_ip[2], sOS_ip[3],
                sOS_subnet[0], sOS_subnet[1], sOS_subnet[2], sOS_subnet[3]);
                
        kprintf("          Gateway  : %d.%d.%d.%d  DNS : %d.%d.%d.%d\n",
                sOS_router[0], sOS_router[1], sOS_router[2], sOS_router[3],
                sOS_dns[0], sOS_dns[1], sOS_dns[2], sOS_dns[3]);
                
        kprintf("          UP BROADCAST RUNNING MULTICAST  MTU: 1500\n");
    }
    else if (strcmp(cmd, "clear") == 0) {
        clear_terminal();
    } 
    else if (strcmp(cmd, "uptime") == 0) {
        if (arg1 && (strcmp(arg1, "--help") == 0 || strcmp(arg1, "-help") == 0)) {
            kprintf("Usage: uptime [OPTION]...\n");
            kprintf("Tell how long the system has been running.\n\n");
            kprintf("  -p, --pretty   show uptime in pretty format\n");
            kprintf("  -s, --seconds  show uptime in raw seconds and ticks\n");
            kprintf("  -v, --verbose  display exhaustive uptime and task statistics\n");
            goto end_prompt;
        }

        uint32_t total_sec = timer_ticks / 100;
        uint32_t days = total_sec / 86400;
        uint32_t hours = (total_sec % 86400) / 3600;
        uint32_t mins = (total_sec % 3600) / 60;
        uint32_t secs = total_sec % 60;

        int total_tasks = 0, running_tasks = 0, ready_tasks = 0, blocked_tasks = 0;
        for (int t = 0; t < MAX_TASKS; t++) {
            if (tasks[t].state != 0) {
                total_tasks++;
                if (tasks[t].state == 1) running_tasks++;
                else if (tasks[t].state == 2) ready_tasks++;
                else if (tasks[t].state == 4) blocked_tasks++;
            }
        }

        if (arg1 && (strcmp(arg1, "-p") == 0 || strcmp(arg1, "--pretty") == 0)) {
            kprintf("up ");
            int printed = 0;
            if (days > 0) {
                kprintf("%d day%s", days, days > 1 ? "s" : "");
                printed = 1;
            }
            if (hours > 0) {
                if (printed) kprintf(", ");
                kprintf("%d hour%s", hours, hours > 1 ? "s" : "");
                printed = 1;
            }
            if (mins > 0) {
                if (printed) kprintf(", ");
                kprintf("%d minute%s", mins, mins > 1 ? "s" : "");
                printed = 1;
            }
            if (secs > 0 || !printed) {
                if (printed) kprintf(", ");
                kprintf("%d second%s", secs, secs > 1 ? "s" : "");
            }
            kprintf("\n");
            goto end_prompt;
        }

        if (arg1 && (strcmp(arg1, "-s") == 0 || strcmp(arg1, "--seconds") == 0)) {
            kprintf("up %d seconds (%d ticks at 100 Hz)\n", total_sec, timer_ticks);
            goto end_prompt;
        }

        if (arg1 && (strcmp(arg1, "-v") == 0 || strcmp(arg1, "--verbose") == 0)) {
            kprintf("System Uptime & Activity:\n");
            kprintf("  Uptime        : %d day%s, %d hour%s, %d min%s, %d sec%s\n",
                    days, days == 1 ? "" : "s",
                    hours, hours == 1 ? "" : "s",
                    mins, mins == 1 ? "" : "s",
                    secs, secs == 1 ? "" : "s");
            kprintf("  Total Seconds : %d s (Timer ticks: %d at 100 Hz)\n", total_sec, timer_ticks);
            kprintf("  Active User   : %s (UID: %d)\n", current_user, current_uid);
            kprintf("  Active Tasks  : %d total (%d running, %d ready, %d blocked)\n",
                    total_tasks, running_tasks, ready_tasks, blocked_tasks);
            goto end_prompt;
        }

        /* Default standard Unix uptime format */
        kprintf("up ");
        if (days > 0) {
            kprintf("%d day%s, ", days, days == 1 ? "" : "s");
        }
        if (hours > 0 || days > 0) {
            kprintf("%d:%s%d, ", hours, mins < 10 ? "0" : "", mins);
        } else {
            kprintf("%d min%s, ", mins, mins == 1 ? "" : "s");
        }
        kprintf("1 user (%s), load: %d tasks (%d running, %d blocked)\n",
                current_user, total_tasks, running_tasks, blocked_tasks);
    } 
    else if (strcmp(cmd, "ram") == 0 || strcmp(cmd, "free") == 0) {
        if (arg1 && (strcmp(arg1, "--help") == 0 || strcmp(arg1, "-help") == 0)) {
            kprintf("Usage: %s [OPTION]...\n", cmd);
            kprintf("Display amount of free and used memory in the system.\n\n");
            kprintf("  -h, --human-readable  show output in human-readable format\n");
            kprintf("  -m, --mega            show output in megabytes\n");
            kprintf("  -k, --kilo            show output in kilobytes (default)\n");
            kprintf("  -v, --verbose         display exhaustive memory and heap statistics\n");
            goto end_prompt;
        }

        uint32_t total_kb = 0, used_kb = 0, free_kb = 0;
        get_pmm_stats(&total_kb, &used_kb, &free_kb);

        uint32_t heap_total = 0, heap_used = 0, heap_free = 0;
        get_heap_stats(&heap_total, &heap_used, &heap_free);
        uint32_t heap_kb = heap_total / 1024;

        int is_human = (arg1 && (strcmp(arg1, "-h") == 0 || strcmp(arg1, "--human-readable") == 0));
        int is_mega = (arg1 && (strcmp(arg1, "-m") == 0 || strcmp(arg1, "--mega") == 0));
        int is_verbose = (arg1 && (strcmp(arg1, "-v") == 0 || strcmp(arg1, "--verbose") == 0));

        if (is_verbose) {
            uint32_t pct = total_kb > 0 ? (used_kb * 100) / total_kb : 0;
            kprintf("System Memory Statistics:\n");
            kprintf("  Physical Total : %d MB (%d KB, %d pages)\n", total_kb / 1024, total_kb, total_kb / 4);
            kprintf("  Physical Used  : %d MB (%d KB) [%d%%]\n", used_kb / 1024, used_kb, pct);
            kprintf("  Physical Free  : %d MB (%d KB) [%d%%]\n", free_kb / 1024, free_kb, 100 - pct);
            kprintf("  Kernel Heap    : %d KB total (%d MB at 0x10000000)\n", heap_kb, heap_kb / 1024);
            kprintf("    - Used       : %d KB\n", heap_used / 1024);
            kprintf("    - Free       : %d KB\n", heap_free / 1024);
            kprintf("  Page Directory : 32-bit x86 Two-Level Paging (Identity-mapped 64 MB)\n");
            goto end_prompt;
        }

        if (is_human) {
            char t_str[16], u_str[16], f_str[16], b_str[16];
            util_format_human_size(total_kb, t_str);
            util_format_human_size(used_kb, u_str);
            util_format_human_size(free_kb, f_str);
            util_format_human_size(heap_kb, b_str);

            kprintf("               total        used        free      shared  buff/cache   available\n");
            kprintf("Mem:    ");
            util_print_right_aligned_str(t_str, 12);
            util_print_right_aligned_str(u_str, 12);
            util_print_right_aligned_str(f_str, 12);
            util_print_right_aligned_str("0B", 12);
            util_print_right_aligned_str(b_str, 12);
            util_print_right_aligned_str(f_str, 12);
            kprintf("\nSwap:   ");
            util_print_right_aligned_str("0B", 12);
            util_print_right_aligned_str("0B", 12);
            util_print_right_aligned_str("0B", 12);
            kprintf("\n");
            goto end_prompt;
        }

        if (is_mega) {
            kprintf("               total        used        free      shared  buff/cache   available\n");
            kprintf("Mem:    ");
            util_print_right_aligned_num(total_kb / 1024, 12);
            util_print_right_aligned_num(used_kb / 1024, 12);
            util_print_right_aligned_num(free_kb / 1024, 12);
            util_print_right_aligned_num(0, 12);
            util_print_right_aligned_num(heap_kb / 1024, 12);
            util_print_right_aligned_num(free_kb / 1024, 12);
            kprintf("\nSwap:   ");
            util_print_right_aligned_num(0, 12);
            util_print_right_aligned_num(0, 12);
            util_print_right_aligned_num(0, 12);
            kprintf("\n");
            goto end_prompt;
        }

        /* Default: Kilobytes (POSIX standard) */
        kprintf("               total        used        free      shared  buff/cache   available\n");
        kprintf("Mem:    ");
        util_print_right_aligned_num(total_kb, 12);
        util_print_right_aligned_num(used_kb, 12);
        util_print_right_aligned_num(free_kb, 12);
        util_print_right_aligned_num(0, 12);
        util_print_right_aligned_num(heap_kb, 12);
        util_print_right_aligned_num(free_kb, 12);
        kprintf("\nSwap:   ");
        util_print_right_aligned_num(0, 12);
        util_print_right_aligned_num(0, 12);
        util_print_right_aligned_num(0, 12);
        kprintf("\n");
    } 
    else if (strcmp(cmd, "ls") == 0) {
        fs_ls(arg1);
    } 
    else if (strcmp(cmd, "cd") == 0) {
        if (!arg1 || strcmp(arg1, "~") == 0) {
            if (current_uid == 0) {
                fs_cd("/");
            } else {
                char home_dir[64] = "/home/";
                int hi = 6;
                for (int i = 0; current_user[i] && hi < 60; i++) home_dir[hi++] = current_user[i];
                home_dir[hi] = '\0';
                fs_cd(home_dir);
            }
        } else if (arg1[0] == '~' && (arg1[1] == '/' || arg1[1] == '\0')) {
            char target[128];
            int ti = 0;
            if (current_uid == 0) {
                target[ti++] = '/';
            } else {
                const char* h = "/home/";
                for (int i = 0; h[i]; i++) target[ti++] = h[i];
                for (int i = 0; current_user[i] && ti < 60; i++) target[ti++] = current_user[i];
            }
            if (arg1[1] == '/') {
                int ai = 2;
                if (ti > 0 && target[ti - 1] != '/') target[ti++] = '/';
                while (arg1[ai] && ti < 127) target[ti++] = arg1[ai++];
            }
            target[ti] = '\0';
            fs_cd(target);
        } else {
            fs_cd(arg1);
        }
    }
    else if (strcmp(cmd, "mkdir") == 0) {
        if (arg1 && (strcmp(arg1, "-p") == 0 || strcmp(arg1, "--parents") == 0)) {
            if (arg2) fs_mkdir(arg2);
            else kprintf("Usage: mkdir [-p] <directory>\n");
        } else if (arg1) {
            fs_mkdir(arg1);
        } else {
            kprintf("Usage: mkdir [-p] <directory>\n");
        }
    }
    else if (strcmp(cmd, "rm") == 0) {
        fs_rm(arg1, arg2);
    }
    else if (strcmp(cmd, "touch") == 0) {
        if (arg1) fs_touch(arg1);
        else kprintf("Usage: touch <filename>\n");
    }
    else if (strcmp(cmd, "write") == 0) {
        if (arg1 && arg_rest) {
            if (!fs_write(arg1, arg_rest)) {
                if (fs_error == FS_ERR_PERMISSION) {
                    kprintf("Error: Permission denied.\n");
                } else {
                    kprintf("Error: Write failed.\n");
                }
            }
        } else {
            kprintf("Usage: write <filename> <text to write>\n");
        }
    }
    else if (strcmp(cmd, "echo") == 0) {
        int i = 0;
        while (raw_buf[i] == ' ') i++;
        while (raw_buf[i] && raw_buf[i] != ' ') i++;
        while (raw_buf[i] == ' ') i++;

        int newline = 1;
        if (raw_buf[i] == '-' && raw_buf[i + 1] == 'n' && (raw_buf[i + 2] == ' ' || raw_buf[i + 2] == '\0')) {
            newline = 0;
            i += 2;
            while (raw_buf[i] == ' ') i++;
        }

        char* text = &raw_buf[i];
        int len = 0;
        while (text[len]) len++;
        if (len >= 2 && ((text[0] == '"' && text[len - 1] == '"') || (text[0] == '\'' && text[len - 1] == '\''))) {
            text[len - 1] = '\0';
            text++;
        } else {
            while (len > 0 && text[len - 1] == ' ') {
                text[--len] = '\0';
            }
        }

        if (newline) {
            kprintf("%s\n", text);
        } else {
            kprintf("%s", text);
        }
    }
    else if (strcmp(cmd, "cat") == 0) {
        if (arg1 != NULL) {
            fs_cat(arg1);
        } else if (current_task >= 0 && tasks[current_task].open_files[0].is_used &&
                   tasks[current_task].open_files[0].node != NULL &&
                   tasks[current_task].open_files[0].node != vfs_get_tty_node()) {
            file_descriptor_t* in_fd = &tasks[current_task].open_files[0];
            uint8_t* buf = (uint8_t*)kmalloc(512);
            if (buf) {
                int r;
                while ((r = vfs_read(in_fd->node, in_fd->offset, 512, buf)) > 0) {
                    if (in_fd->node->type == VFS_FILE) {
                        in_fd->offset += (uint32_t)r;
                    }
                    for (int j = 0; j < r; j++) {
                        kputc((char)buf[j]);
                    }
                }
                kfree(buf);
            }
        } else {
            kprintf("Error: Specify a file (ex: cat root.txt)\n");
        }
    }
    else if (strcmp(cmd, "loop") == 0) {
        create_task(background_loop);
        kprintf("Background task launched! It will count in the background.\n");
    }
    else if (strcmp(cmd, "df") == 0) {
        fs_df(arg1);
    }
    else if (strcmp(cmd, "cp") == 0) {
        if (arg1 && arg2) fs_cp(arg1, arg2);
        else kprintf("Usage: cp <source> <destination>\n");
    }
    else if (strcmp(cmd, "mv") == 0) {
        if (arg1 && arg2) fs_mv(arg1, arg2);
        else kprintf("Usage: mv <source> <destination>\n");
    }
    else if (strcmp(cmd, "run") == 0) {
        if (arg1 != NULL) {
            char target_binary[128];
            if (resolve_binary_path(arg1, target_binary, sizeof(target_binary))) {
                launch_user_binary(target_binary, is_bg);
            } else {
                if (fs_error == FS_ERR_PERMISSION) {
                    kprintf("Error: Permission denied.\n");
                } else {
                    kprintf("Error: '%s': No such file\n", arg1);
                    char file_suggest[13];
                    extern int fs_suggest_file(const char*, char*);
                    if (fs_suggest_file(arg1, file_suggest)) {
                        kprintf("Did you mean '%s'?\n", file_suggest);
                    }
                }
            }
        } else {
            kprintf("Usage: run <filename.sos>\n");
        }
    }
    else if (strcmp(cmd, "ps") == 0) {
        if (arg1 && (strcmp(arg1, "--help") == 0 || strcmp(arg1, "-help") == 0)) {
            kprintf("Usage: ps [OPTION]...\n");
            kprintf("Report a snapshot of the current processes.\n\n");
            kprintf("  -u, -f, --verbose  display full/verbose process format with open file descriptors\n");
            goto end_prompt;
        }

        int verbose = (arg1 && (strcmp(arg1, "-v") == 0 || strcmp(arg1, "-f") == 0 ||
                               strcmp(arg1, "-u") == 0 || strcmp(arg1, "--verbose") == 0));

        if (verbose) {
            kprintf("  PID   UID  TYPE       STATE     MODE  OPEN_FDS\n");
            kprintf("------------------------------------------------\n");
        } else {
            kprintf("  PID   UID  TYPE       STATE     MODE\n");
            kprintf("----------------------------------------\n");
        }

        for (int i = 0; i < MAX_TASKS; i++) {
            if (tasks[i].state != 0) {
                int is_user_app = (tasks[i].page_directory != NULL &&
                                   tasks[i].page_directory != kernel_page_directory) ||
                                  tasks[i].code_page != NULL;
                const char* type = (i == 0) ? "Shell" : ((i == IDLE_TASK_ID) ? "Idle" : (is_user_app ? "UserApp" : "SysTask"));
                const char* state = (tasks[i].state == 1) ? "RUNNING" : ((tasks[i].state == 3) ? "ZOMBIE" : ((tasks[i].state == 4) ? "BLOCKED" : "READY"));
                const char* mode = tasks[i].is_background ? "bg" : "fg";

                util_print_right_aligned_num(i, 5);
                util_print_right_aligned_num(tasks[i].uid, 6);
                kprintf("  ");
                util_print_aligned_str(type, 11);
                util_print_aligned_str(state, 10);
                util_print_aligned_str(mode, 6);
                if (verbose) {
                    int open_fds = 0;
                    for (int f = 0; f < MAX_OPEN_FILES; f++) {
                        if (tasks[i].open_files[f].is_used) open_fds++;
                    }
                    util_print_right_aligned_num(open_fds, 8);
                }
                kprintf("\n");
            }
        }
    }
    else if (strcmp(cmd, "kill") == 0) {
        if (arg1 != NULL) {
            int pid = 0; char* p = arg1;
            while (*p >= '0' && *p <= '9') { pid = pid * 10 + (*p - '0'); p++; }
            if (pid == 0) {
                kprintf("Error: Cannot kill the system Shell.\n");
            } else if (pid == IDLE_TASK_ID) {
                kprintf("Error: Cannot kill the Idle task.\n");
            } else if (pid >= MAX_TASKS || tasks[pid].state == 0 || tasks[pid].state == 3) {
                kprintf("Error: No active process with PID %d.\n", pid);
            } else {
                /* SECURITY: Only the creator (or root UID 0) can kill the task */
                if (current_uid != 0 && tasks[pid].uid != current_uid) {
                    kprintf("Error: Operation not permitted.\n");
                } else {
                    terminate_task(pid);
                    gui_destroy_windows_by_pid((uint32_t)pid);
                    wake_up(&exit_queue);
                    kprintf("Process %d terminated and memory freed.\n", pid);
                }
            }
        } else {
            kprintf("Usage: kill <PID>\n");
        }
    }
    else if (strcmp(cmd, "about") == 0) {
        kprintf("        ________     _________\n");
        kprintf("  ______\\_____  \\   /   _____/\n");
        kprintf(" /  ___/ /   |   \\  \\_____  \\ \n");
        kprintf(" \\___ \\ /    |    \\ /        \\ \n");
        kprintf("/____  >\\_______  //_______  /\n");
        kprintf("     \\/         \\/         \\/ \n\n");
        kprintf("sOS (Simple Operating System) - v%s\n", SOS_VERSION); 
        kprintf("Arch  : i686 (32-bit x86 Intel)\n");
        kprintf("Memory: %d MB\n", total_ram_kb / 1024);
        kprintf("FS    : FAT32 (ATA PIO Mode)\n");
        kprintf("Uptime: %d sec\n", timer_ticks / 100);
        kprintf("Author: LFM57\n\n");
    }
    else if (strcmp(cmd, "uname") == 0) {
        if (arg1 == NULL || strcmp(arg1, "-s") == 0) {
            kprintf("sOS\n");
        } else if (strcmp(arg1, "-a") == 0 || strcmp(arg1, "--all") == 0) {
            kprintf("sOS sOS-i686 %s i686 GNU/sOS\n", SOS_VERSION);
        } else if (strcmp(arg1, "-r") == 0 || strcmp(arg1, "--kernel-release") == 0) {
            kprintf("%s\n", SOS_VERSION);
        } else if (strcmp(arg1, "-m") == 0 || strcmp(arg1, "-p") == 0 || strcmp(arg1, "-i") == 0 || strcmp(arg1, "--machine") == 0) {
            kprintf("i686\n");
        } else if (strcmp(arg1, "-o") == 0 || strcmp(arg1, "--operating-system") == 0) {
            kprintf("GNU/sOS\n");
        } else if (strcmp(arg1, "--help") == 0 || strcmp(arg1, "-help") == 0) {
            kprintf("Usage: uname [OPTION]...\n");
            kprintf("Print system information.\n\n");
            kprintf("  -a, --all               print all information\n");
            kprintf("  -s, --kernel-name       print the kernel name (default)\n");
            kprintf("  -r, --kernel-release    print the kernel release\n");
            kprintf("  -m, --machine           print the machine hardware name\n");
            kprintf("  -o, --operating-system  print the operating system name\n");
        } else {
            kprintf("uname: invalid option -- '%s'\nTry 'uname --help' for more information.\n", arg1);
        }
    }
    else if (strcmp(cmd, "shutdown") == 0) {
        if (current_uid != 0) {
            kprintf("Error: Operation not permitted.\n");
            goto end_prompt;
        }

        int reboot = 0;
        if (arg1 != NULL) {
            if (strcmp(arg1, "-r") == 0 || strcmp(arg1, "--reboot") == 0) {
                reboot = 1;
            } else {
                kprintf("Usage: shutdown [-r]\n");
                goto end_prompt;
            }
        }

        if (reboot) {
            kprintf("Are you sure you want to reboot? [y/N]: ");
            char choice = wait_key();
            kprintf("%c\n", choice); 
            if (choice == 'y' || choice == 'Y') {
                kprintf("Rebooting sOS cleanly...\n");
                system_reboot();
            } else {
                kprintf("Reboot aborted.\n");
            }
        } else {
            kprintf("Are you sure you want to shutdown? [y/N]: ");
            char choice = wait_key();
            kprintf("%c\n", choice); 
            if (choice == 'y' || choice == 'Y') {
                kprintf("Shutting down sOS cleanly...\n");
                system_shutdown();
            } else {
                kprintf("Shutdown aborted.\n");
            }
        }
    }
    else if (strcmp(cmd, "whoami") == 0) {
        if (arg1 && (strcmp(arg1, "-u") == 0 || strcmp(arg1, "--uid") == 0)) {
            kprintf("%d\n", current_uid);
        } else if (arg1 && (strcmp(arg1, "-n") == 0 || strcmp(arg1, "--name") == 0)) {
            kprintf("%s\n", current_user);
        } else if (arg1 && (strcmp(arg1, "-v") == 0 || strcmp(arg1, "--verbose") == 0)) {
            kprintf("User: %s (UID: %d, Role: %s)\n", current_user, current_uid, current_uid == 0 ? "root/superuser" : "standard user");
        } else if (arg1 && (strcmp(arg1, "--help") == 0 || strcmp(arg1, "-help") == 0)) {
            kprintf("Usage: whoami [OPTION]...\nPrint current active user details.\n  -u, --uid      print effective UID only\n  -n, --name     print username only\n  -v, --verbose  print detailed user and privilege role\n");
        } else {
            kprintf("User: %s (UID: %d)\n", current_user, current_uid);
        }
    }
    else if (strcmp(cmd, "chown") == 0) {
        if (arg1 && arg2) {
            int new_uid = 0; char* p = arg2;
            while (*p >= '0' && *p <= '9') { new_uid = new_uid * 10 + (*p - '0'); p++; }
            fs_chown(arg1, (uint8_t)new_uid);
        } else kprintf("Usage: chown <file> <uid>\n");
    }
    else if (strcmp(cmd, "chmod") == 0) {
        if (arg1 && arg2) {
            uint8_t perms = 0; char* p = arg1;
            while(*p) {
                perms *= 16;
                if (*p >= '0' && *p <= '9') perms += *p - '0';
                else if (*p >= 'a' && *p <= 'f') perms += *p - 'a' + 10;
                else if (*p >= 'A' && *p <= 'F') perms += *p - 'A' + 10;
                p++;
            }
            fs_chmod(arg2, perms);
        } else kprintf("Usage: chmod <hex_perms> <file> (ex: chmod 70 secret.txt)\n");
    }
    else if (strcmp(cmd, "su") == 0) {
        if (arg1 == NULL) arg1 = "root";
        char real_pass[32]; uint8_t uid;
        if (get_user_info(arg1, real_pass, &uid)) {
            kprintf("Password: ");
            char pass[32];
            if (!kernel_gets(pass, 32, 1, 1)) {
                goto end_prompt;
            }
            if (check_password(pass, real_pass)) {
                current_uid = uid; custom_strcpy(current_user, arg1);
                kprintf("Switched to user %s.\n", current_user);
                
                /* [FIX] Return to the root first to target the correct directory */
                fs_cd("/");
                
                uint8_t prev_uid = current_uid;
                current_uid = 0; /* Switch to Root for chown/chmod */
                fs_chown("/home", 8);
                fs_chmod("/home", 0x40);
                current_uid = prev_uid;

                if (current_uid != 0) {
                    char home_dir[64] = "/home/";
                    int hi = 6;
                    for (int i = 0; arg1[i] && hi < 60; i++) home_dir[hi++] = arg1[i];
                    home_dir[hi] = '\0';

                    current_uid = 0; /* Switch to Root for chown/chmod */
                    fs_chown(home_dir, uid);
                    fs_chmod(home_dir, 0x30);
                    current_uid = uid; /* Restores user original identity */
                    
                    fs_cd(home_dir); /* Move into his personal folder */
                }
            } else kprintf("su: Authentication failure\n");
        } else kprintf("su: user %s does not exist\n", arg1);
    }
    else if (strcmp(cmd, "sudo") == 0) {
        if (arg1 == NULL) { kprintf("Usage: sudo <command>\n"); goto end_prompt; }
        
        char real_pass[32]; uint8_t dummy_uid;
        if (get_user_info("root", real_pass, &dummy_uid)) {
            kprintf("[sudo] password for root: ");
            char pass[32];
            if (!kernel_gets(pass, 32, 1, 1)) {
                goto end_prompt;
            }
            if (check_password(pass, real_pass)) {
                uint8_t old_uid = current_uid;
                char old_user[32];
                custom_strcpy(old_user, current_user);
                
                current_uid = 0; 
                
                int i = 0; 
                while (raw_buf[i] && raw_buf[i] != ' ') i++; 
                while (raw_buf[i] && raw_buf[i] == ' ') i++; 
                
                execute_single_command(&raw_buf[i], is_bg); 
                    
                /* [SECURITY FIX] Restore credentials only if the session has not been reset */
                if (!session_reset) {
                    current_uid = old_uid; 
                    custom_strcpy(current_user, old_user);
                }
                return;
            } else kprintf("sudo: 1 incorrect password attempt\n");
        }
    }
    else if (strcmp(cmd, "userlist") == 0) {
        if (arg1 == NULL) {
            kprintf("Usage: userlist <list|add|remove> [args]\n");
            goto end_prompt;
        }
        
        /* 1. ACTION: LIST */
        if (strcmp(arg1, "list") == 0) {
            uint8_t* buf; uint32_t size;
            uint8_t old_uid = current_uid; current_uid = 0; /* Temporarly Root */
            if (!fs_load_file("/passwd", &buf, &size)) {
                kprintf("Error: Could not read /passwd\n"); current_uid = old_uid; goto end_prompt;
            }
            current_uid = old_uid;
            
            kprintf("UID | Username    | Password Details\n");
            kprintf("------------------------------------\n");
            uint32_t i = 0;
            while (i < size) {
                char u[32], p[32], id_str[8]; int ui=0, pi=0, idi=0;
                while(i < size && buf[i] != ':' && buf[i] != '\n') { if(ui<31) u[ui++] = buf[i]; i++; } u[ui] = '\0';
                if (i < size && buf[i] == ':') i++;
                while(i < size && buf[i] != ':' && buf[i] != '\n') { if(pi<31) p[pi++] = buf[i]; i++; } p[pi] = '\0';
                if (i < size && buf[i] == ':') i++;
                while(i < size && buf[i] != '\n') { if(idi<7) id_str[idi++] = buf[i]; i++; } id_str[idi] = '\0';
                if (i < size && buf[i] == '\n') i++;

                if (ui == 0) continue;
                
                kprintf(" %s  | %s", id_str, u);
                int len = 0; while(u[len]) len++;
                for(int s = len; s < 11; s++) kprintf(" ");
                
                /* [SECURITY] Only Root can see the true hashes */
                if (current_uid == 0) {
                    int dollar_idx = -1;
                    for (int k = 0; p[k]; k++) {
                        if (p[k] == '$') { dollar_idx = k; break; }
                    }
                    
                    /* If a '$' separator is found, split and print Salt + Hash */
                    if (dollar_idx != -1) {
                        p[dollar_idx] = '\0'; /* Split string in-place */
                        char* salt = p;
                        char* hash = &p[dollar_idx + 1];
                        kprintf(" | Salt: %s | Hash: %s\n", salt, hash);
                    } else {
                        /* For backwards compatibility with old unsalted passwords */
                        kprintf(" | Salt: None     | Hash: %s [UNSALTED/INSECURE]\n", p);
                    }
                }
                else {
                    kprintf(" | [HIDDEN]\n");
                }
            }
            kfree(buf);
        }
        
        /* 2. ACTION: ADD */
        else if (strcmp(arg1, "add") == 0) {
            if (current_uid != 0) { kprintf("Error: Operation not permitted.\n"); goto end_prompt; }
            
            /* Internal splitting of the argument (username / password) */
            char* username = arg2; char* password = NULL;
            if (username) {
                char* p_pass = username;
                while (*p_pass && *p_pass != ' ') p_pass++;
                if (*p_pass == ' ') {
                    *p_pass = '\0'; p_pass++;
                    while (*p_pass && *p_pass == ' ') p_pass++;
                    if (*p_pass) password = p_pass;
                }
            }

            if (!username || !password) { kprintf("Usage: userlist add <username> <password>\n"); goto end_prompt; }

            /* Strict character validation to prevent injection */
            char* check_u = username;
            while (*check_u) {
                if (*check_u == ':' || *check_u == '\n' || *check_u == '\r') {
                    kprintf("Error: Username contains invalid characters (':', '\\n', '\\r').\n");
                    goto end_prompt;
                }
                check_u++;
            }

            char* check_p = password;
            while (*check_p) {
                if (*check_p == ':' || *check_p == '\n' || *check_p == '\r') {
                    kprintf("Error: Password contains invalid characters (':', '\\n', '\\r').\n");
                    goto end_prompt;
                }
                check_p++;
            }

            /* Validation of the username length for FAT16 */
            int u_len = 0;
            while (username[u_len] != '\0') u_len++;
            if (u_len > 8) {
                kprintf("Error: Username is too long (max 8 characters allowed for FAT32 8.3 home folder).\n");
                goto end_prompt;
            }

            /* Checks if user already exists */
            char dummy_pass[32]; uint8_t dummy_id;
            if (get_user_info(username, dummy_pass, &dummy_id)) {
                kprintf("Error: User '%s' already exists.\n", username); goto end_prompt;
            }

            /* Searches for the next available UID */
            uint8_t* buf; uint32_t size;
            if (!fs_load_file("/passwd", &buf, &size)) { kprintf("Error: Could not read /passwd\n"); goto end_prompt; }
            uint8_t max_uid = 0; uint32_t offset = 0;
            while (offset < size) {
                char u[32], p[32], id_str[8]; int ui=0, pi=0, idi=0;
                while(offset < size && buf[offset] != ':' && buf[offset] != '\n') { if(ui<31) u[ui++] = buf[offset]; offset++; } u[ui] = '\0';
                if (offset < size && buf[offset] == ':') offset++;
                while(offset < size && buf[offset] != ':' && buf[offset] != '\n') { if(pi<31) p[pi++] = buf[offset]; offset++; } p[pi] = '\0';
                if (offset < size && buf[offset] == ':') offset++;
                while(offset < size && buf[offset] != '\n') { if(idi<7) id_str[idi++] = buf[offset]; offset++; } id_str[idi] = '\0';
                if (offset < size && buf[offset] == '\n') offset++;
                if (ui == 0) continue;
                (void)u;
                (void)p;
                int uid = 0; for(int k=0; k<idi; k++) uid = uid*10 + (id_str[k]-'0');
                if (uid > max_uid) max_uid = uid;
            }
            uint8_t new_uid = max_uid + 1;
            if (new_uid >= 16) { kprintf("Error: Max 15 users supported (UID 1-15).\n"); kfree(buf); goto end_prompt; }

            /* [UPDATED] Salt generation and salted, stretched password hashing */
            char salt[9]; generate_salt(salt);
            char hash_str[9]; hash_password_salted(password, salt, hash_str);
            
            /* Build the final format "salt$hash" (e.g. "a1b2c3d4$e5f6a7b8") */
            char final_store[32];
            int fs_idx = 0;
            for(int k=0; salt[k]; k++) final_store[fs_idx++] = salt[k];
            final_store[fs_idx++] = '$';
            for(int k=0; hash_str[k]; k++) final_store[fs_idx++] = hash_str[k];
            final_store[fs_idx] = '\0';

            /* Creating new line in passwd */
            char new_line[128]; int nl_len = 0;
            char* u_ptr = username; while(*u_ptr) new_line[nl_len++] = *u_ptr++;
            new_line[nl_len++] = ':';
            /* [UPDATED] h_ptr now points to final_store ("salt$hash") instead of the raw hash */
            char* h_ptr = final_store; while(*h_ptr) new_line[nl_len++] = *h_ptr++;
            new_line[nl_len++] = ':';
            if (new_uid >= 10) {
                new_line[nl_len++] = (new_uid / 10) + '0';
                new_line[nl_len++] = (new_uid % 10) + '0';
            } else { new_line[nl_len++] = new_uid + '0'; }
            new_line[nl_len++] = '\n'; new_line[nl_len] = '\0';

            /* Secure allocation of size + 1 for the null terminator */
            uint32_t new_size = size + nl_len;
            uint8_t* new_buf = (uint8_t*)kmalloc(new_size + 1);
            if (new_buf == NULL) {
                kprintf("Error: Out of memory.\n");
                kfree(buf);
                goto end_prompt;
            }
            
            for(uint32_t k=0; k<size; k++) new_buf[k] = buf[k];
            for(int k=0; k<nl_len; k++) new_buf[size + k] = new_line[k];
            new_buf[new_size] = '\0';

            fs_write("/passwd", (const char*)new_buf);
            kfree(buf); kfree(new_buf);

            /* Automatic creation of Home folder */
            char home_dir[64] = "/home/";
            int hi = 6;
            for (int i = 0; username[i] && hi < 60; i++) home_dir[hi++] = username[i];
            home_dir[hi] = '\0';

            fs_chown("/home", 8);
            fs_chmod("/home", 0x40);
            fs_mkdir(home_dir);
            fs_chown(home_dir, new_uid);
            fs_chmod(home_dir, 0x30); /* Standard 0x30 permissions */

            kprintf("User '%s' (UID %d) added. Home directory %s created.\n", username, new_uid, home_dir);
        }
        
        /* 3. ACTION: REMOVE */
        else if (strcmp(arg1, "remove") == 0) {
            if (current_uid != 0) { kprintf("Error: Operation not permitted.\n"); goto end_prompt; }
            char* target = arg2;
            if (!target) { kprintf("Usage: userlist remove <username>\n"); goto end_prompt; }
            if (strcmp(target, "root") == 0) { kprintf("Error: Cannot remove root user.\n"); goto end_prompt; }

            uint8_t* buf; uint32_t size;
            if (!fs_load_file("/passwd", &buf, &size)) { kprintf("Error: Could not read /passwd\n"); goto end_prompt; }

            uint8_t* new_buf = (uint8_t*)kmalloc(size);
            uint32_t new_size = 0; uint32_t offset = 0; int found = 0;

            while (offset < size) {
                uint32_t line_start = offset;
                char u[32]; int ui=0;
                while(offset < size && buf[offset] != ':' && buf[offset] != '\n') { if(ui<31) u[ui++] = buf[offset]; offset++; } u[ui] = '\0';
                while(offset < size && buf[offset] != '\n') offset++;
                if (offset < size && buf[offset] == '\n') offset++;
                uint32_t line_end = offset;

                if (ui == 0) continue;
                if (strcmp(u, target) == 0) { found = 1; continue; } /* We skip this line */

                for(uint32_t k=line_start; k<line_end; k++) new_buf[new_size++] = buf[k];
            }

            if (!found) {
                kprintf("Error: User '%s' not found.\n", target);
                kfree(buf); kfree(new_buf); goto end_prompt;
            }

            new_buf[new_size] = '\0';
            fs_write("/passwd", (const char*)new_buf);
            kfree(buf); kfree(new_buf);

            kprintf("User '%s' removed from /passwd.\n", target);

            if (strcmp(target, current_user) == 0) {
                logout_and_login("\nYour account has been deleted, please log into an existing one.");
                return;
            }
        }
    }
    else if (strcmp(cmd, "nano") == 0) {
        if (arg1 != NULL) {
            char nano_file[256];
            int k = 0;
            while (arg1[k] && k < (int)sizeof(nano_file) - 1) { nano_file[k] = arg1[k]; k++; }
            nano_file[k] = '\0';
            run_nano(nano_file);
        } else if (current_task >= 0 && tasks[current_task].open_files[0].is_used &&
                   tasks[current_task].open_files[0].node != NULL &&
                   tasks[current_task].open_files[0].node != vfs_get_tty_node()) {
            run_nano("piped.txt");
        } else {
            kprintf("Usage: nano <file>\n");
        }
    }
    else if (strcmp(cmd, "hex") == 0) {
        if (arg1 != NULL) {
            char hex_file[256];
            int k = 0;
            while (arg1[k] && k < (int)sizeof(hex_file) - 1) { hex_file[k] = arg1[k]; k++; }
            hex_file[k] = '\0';
            run_hexdump(hex_file);
        } else {
            kprintf("Usage: hex <filename>\n");
        }
    }
    else if (strcmp(cmd, "passwd") == 0) {
        char* target = arg1;
        if (target == NULL) {
            target = current_user; /* Default: current user */
        }
        
        /* [SECURITY] A non-root user cannot target an other account */
        if (current_uid != 0 && strcmp(target, current_user) != 0) {
            kprintf("Error: Operation not permitted.\n");
            goto end_prompt;
        }
        
        /* 1. If we are not root, we first need the CURRENT password */
        if (current_uid != 0) {
            char real_pass[32]; uint8_t dummy_uid;
            if (get_user_info(current_user, real_pass, &dummy_uid)) {
                kprintf("Current password: ");
                char pass[32];
                if (!kernel_gets(pass, 32, 1, 1)) {
                    goto end_prompt;
                }
                if (!check_password(pass, real_pass)) {
                    kprintf("passwd: Authentication failure\n");
                    goto end_prompt;
                }
            } else {
                kprintf("Error: Could not retrieve current user info.\n");
                goto end_prompt;
            }
        }
        
        /* 2. NEW password input */
        kprintf("New password: ");
        char new_pass[32];
        if (!kernel_gets(new_pass, 32, 1, 1)) {
            goto end_prompt;
        }
        
        /* 3. Security Check */
        kprintf("Retype new password: ");
        char re_pass[32];
        if (!kernel_gets(re_pass, 32, 1, 1)) {
            goto end_prompt;
        }
        
        if (strcmp(new_pass, re_pass) != 0) {
            kprintf("Error: Passwords do not match.\n");
            goto end_prompt;
        }
        
        /* 4. [UPDATED] Salted and stretched hash calculation and write */
        char salt[9]; generate_salt(salt);
        char hash_str[9]; hash_password_salted(new_pass, salt, hash_str);
        
        /* Build the final format "salt$hash" (e.g. "a1b2c3d4$e5f6a7b8") */
        char final_store[32];
        int fs_idx = 0;
        for(int k=0; salt[k]; k++) final_store[fs_idx++] = salt[k];
        final_store[fs_idx++] = '$';
        for(int k=0; hash_str[k]; k++) final_store[fs_idx++] = hash_str[k];
        final_store[fs_idx] = '\0';
        
        /* Save the updated "salt$hash" string to /passwd */
        if (update_user_password(target, final_store)) {
            kprintf("passwd: password updated successfully.\n");
        } else {
            kprintf("Error: User '%s' not found.\n", target);
        }
    }
    /* --- WGET COMMAND WITH AUTOMATIC UPDATE VERIFICATION --- */
    else if (strcmp(cmd, "wget") == 0) {
        if (!arg1 || !arg2) {
            kprintf("Usage: wget <http://domain.com:port/path> <out.txt>\n");
            goto end_prompt;
        }

        char* url = arg1;
        if (url[0] == 'h' && url[1] == 't' && url[2] == 't' && url[3] == 'p' && 
            url[4] == 's' && url[5] == ':' && url[6] == '/' && url[7] == '/') {
            kprintf("Error: HTTPS is not supported. Please use HTTP URLs.\n");
            if (ota_in_progress) ota_error_occurred = 1;
            goto end_prompt;
        }
        
        if (url[0] == 'h' && url[1] == 't' && url[2] == 't' && url[3] == 'p' && 
            url[4] == ':' && url[5] == '/' && url[6] == '/') {
            url += 7;
        }

        char host[64] = {0}; char path[128] = {0};
        int i = 0;
        while (url[i] && url[i] != '/' && i < 63) { host[i] = url[i]; i++; }
        host[i] = '\0';
        
        if (url[i] == '/') {
            int j = 0;
            while (url[i] && j < 127) path[j++] = url[i++];
            path[j] = '\0';
        } else { 
            path[0] = '/'; path[1] = '\0'; 
        }

        /* Extract optional port (e.g. host:8080) */
        uint16_t port = 80;
        for (int k = 0; host[k] != '\0'; k++) {
            if (host[k] == ':') {
                host[k] = '\0'; /* Split string at colon */
                port = 0;
                int p_idx = k + 1;
                while (host[p_idx] >= '0' && host[p_idx] <= '9') {
                    port = port * 10 + (host[p_idx] - '0');
                    p_idx++;
                }
                break;
            }
        }

        kprintf("Downloading from %s:%d%s...\n", host, port, path);
        
        uint8_t* dl_data = NULL;
        uint32_t dl_size = 0;
        
        if (http_get(host, port, path, &dl_data, &dl_size)) {
            if (ota_in_progress) {
                /* AUTOMATIC SIGNATURE VERIFICATION FOR DOWNLOADED UPDATE FILES */
                char sig_path[160];
                custom_strcpy(sig_path, path);
                int sp_len = 0;
                while (sig_path[sp_len]) sp_len++;
                if (sp_len + 4 < (int)sizeof(sig_path)) {
                    sig_path[sp_len++] = '.';
                    sig_path[sp_len++] = 's';
                    sig_path[sp_len++] = 'i';
                    sig_path[sp_len++] = 'g';
                    sig_path[sp_len] = '\0';
                }
                
                uint8_t* sig_data = NULL;
                uint32_t sig_len = 0;
                kprintf("[+] Fetching signature from %s:%d%s...\n", host, port, sig_path);
                int got_sig = http_get(host, port, sig_path, &sig_data, &sig_len);
                if (!got_sig) {
                    /* Try alternate signature replacing extension (e.g. /kernel.bin -> /kernel.sig) */
                    char alt_sig[160];
                    custom_strcpy(alt_sig, path);
                    int dot_pos = -1;
                    for (int d = 0; alt_sig[d] != '\0'; d++) {
                        if (alt_sig[d] == '.') dot_pos = d;
                        else if (alt_sig[d] == '/') dot_pos = -1;
                    }
                    if (dot_pos > 0) {
                        alt_sig[dot_pos] = '\0';
                        int ap_len = dot_pos;
                        alt_sig[ap_len++] = '.';
                        alt_sig[ap_len++] = 's';
                        alt_sig[ap_len++] = 'i';
                        alt_sig[ap_len++] = 'g';
                        alt_sig[ap_len] = '\0';
                        kprintf("[+] Trying alternate signature %s:%d%s...\n", host, port, alt_sig);
                        got_sig = http_get(host, port, alt_sig, &sig_data, &sig_len);
                    }
                }
                
                if (!got_sig) {
                    if (!ota_force_mode) {
                        kprintf("\n\033[31mCRITICAL ERROR: Signature missing for %s! Aborting to prevent corruption.\033[0m\n", path);
                        kfree(dl_data);
                        ota_error_occurred = 1;
                        goto end_prompt;
                    }
                    kprintf("\n\033[33m[WARNING] Signature missing for %s! Proceeding anyway (--force).\033[0m\n", path);
                } else {
                    /* Strip trailing newline or carriage return */
                    while (sig_len > 0 && (sig_data[sig_len - 1] == '\r' || sig_data[sig_len - 1] == '\n' || sig_data[sig_len - 1] == ' ')) {
                        sig_len--;
                    }
                    if (sig_len != 64) {
                        if (!ota_force_mode) {
                            kprintf("\n\033[31mCRITICAL ERROR: Invalid signature length (%d) for %s! Expected 64.\033[0m\n", sig_len, path);
                            kfree(sig_data);
                            kfree(dl_data);
                            ota_error_occurred = 1;
                            goto end_prompt;
                        }
                        kprintf("\n\033[33m[WARNING] Invalid signature length (%d) for %s! Proceeding anyway (--force).\033[0m\n", sig_len, path);
                    } else {
                        uint8_t mac[32];
                        const uint8_t key[] = "sOS_super_secret_ota_key_2024";
                        hmac_sha256(key, 29, dl_data, dl_size, mac);
                        char mac_hex[65];
                        bin_to_hex(mac, 32, mac_hex);
                        
                        int match = 1;
                        for (int j = 0; j < 64; j++) {
                            if (mac_hex[j] != sig_data[j]) { match = 0; break; }
                        }
                        
                        if (!match) {
                            if (!ota_force_mode) {
                                kprintf("\n\033[31mCRITICAL ERROR: Signature mismatch for %s! File is corrupt or tampered with.\033[0m\n", path);
                                kfree(sig_data);
                                kfree(dl_data);
                                ota_error_occurred = 1;
                                goto end_prompt;
                            }
                            kprintf("\n\033[33m[WARNING] Signature mismatch for %s! Proceeding anyway (--force).\033[0m\n", path);
                        } else {
                            kprintf("[+] Signature verified successfully for %s!\n", path);
                        }
                    }
                    kfree(sig_data);
                }
            }
            
            kprintf("Saving %d bytes to '%s'...\n", dl_size, arg2);
            extern int fs_write_bin(const char*, uint8_t*, uint32_t);
            if (fs_write_bin(arg2, dl_data, dl_size)) {
                kprintf("Success! Saved '%s'.\n", arg2);
            } else {
                kprintf("Error: File system write failed for '%s'.\n", arg2);
                if (ota_in_progress) ota_error_occurred = 1;
            }
            kfree(dl_data);
        } else {
            kprintf("Error: Download failed or timeout for %s.\n", path);
            if (ota_in_progress) ota_error_occurred = 1;
        }
    }
    else if (strcmp(cmd, "update") == 0) {
        if (current_uid != 0) {
            kprintf("Error: Operation not permitted.\n");
            goto end_prompt;
        }

        int force_update = 0;
        char* server_arg = NULL;
        char* inst_arg = NULL;

        if (arg1 && (strcmp(arg1, "-f") == 0 || strcmp(arg1, "--force") == 0)) {
            force_update = 1;
            server_arg = arg2;
            inst_arg = arg_rest;
        } else if (arg2 && (strcmp(arg2, "-f") == 0 || strcmp(arg2, "--force") == 0)) {
            force_update = 1;
            server_arg = arg1;
        } else {
            server_arg = arg1;
            inst_arg = arg2;
        }

        if (!server_arg) {
            kprintf("Usage: sudo update [-f|--force] <server_ip:port> [instruction_file]\n");
            kprintf("Example: sudo update 10.0.2.2:8080\n");
            goto end_prompt;
        }

        kprintf("========================================\n");
        kprintf("       sOS Over-The-Air Update          \n");
        kprintf("========================================\n");

        /* Parse host and optional port from server_arg (e.g. 10.0.2.2:8080) */
        char host[64];
        uint16_t port = 80;
        int idx = 0;
        while (server_arg[idx] && server_arg[idx] != ':' && server_arg[idx] != ' ' && idx < 63) {
            host[idx] = server_arg[idx];
            idx++;
        }
        host[idx] = '\0';
        if (server_arg[idx] == ':') {
            idx++;
            port = 0;
            while (server_arg[idx] >= '0' && server_arg[idx] <= '9') {
                port = port * 10 + (server_arg[idx] - '0');
                idx++;
            }
        }

        /* Save to global OTA state for variable expansion during command execution */
        custom_strcpy(ota_server_str, server_arg);
        custom_strcpy(ota_server_host, host);
        ota_server_port = port;

        /* Target instructions file */
        char inst_file[64];
        char sig_file[64];
        if (inst_arg) {
            if (inst_arg[0] == '/') {
                custom_strcpy(inst_file, inst_arg);
            } else {
                inst_file[0] = '/';
                custom_strcpy(&inst_file[1], inst_arg);
            }
            custom_strcpy(sig_file, inst_file);
            int sl = 0; while (sig_file[sl]) sl++;
            sig_file[sl++] = '.'; sig_file[sl++] = 's'; sig_file[sl++] = 'i'; sig_file[sl++] = 'g'; sig_file[sl] = '\0';
        } else {
            custom_strcpy(inst_file, "/uinstruct");
            custom_strcpy(sig_file, "/uinstruct.sig");
        }

        uint8_t* sig_data = NULL;
        uint32_t sig_len = 0;
        kprintf("[1/3] Fetching update instructions signature from %s:%d...\n", host, port);
        int got_sig = http_get(host, port, sig_file, &sig_data, &sig_len);
        if (!got_sig && !inst_arg) {
            /* Fallback to /uintruct.sig */
            custom_strcpy(inst_file, "/uintruct");
            custom_strcpy(sig_file, "/uintruct.sig");
            got_sig = http_get(host, port, sig_file, &sig_data, &sig_len);
        }

        /* If instructions file signature is not found, check for legacy kernel.sig update */
        if (!got_sig) {
            if (http_get(host, port, "/kernel.sig", &sig_data, &sig_len)) {
                kprintf("[INFO] No uinstruct found. Falling back to legacy kernel update...\n");
                while (sig_len > 0 && (sig_data[sig_len - 1] == '\r' || sig_data[sig_len - 1] == '\n' || sig_data[sig_len - 1] == ' ')) {
                    sig_len--;
                }
                if (sig_len != 64) {
                    kprintf("Error: Invalid signature length (%d bytes). Expected exactly 64.\n", sig_len);
                    kfree(sig_data);
                    goto end_prompt;
                }
                uint8_t* bin_data = NULL;
                uint32_t bin_len = 0;
                kprintf("[2/4] Downloading kernel.bin...\n");
                if (!http_get(host, port, "/kernel.bin", &bin_data, &bin_len)) {
                    kprintf("Error: Could not download /kernel.bin from %s:%d\n", host, port);
                    kfree(sig_data);
                    goto end_prompt;
                }
                kprintf("[3/4] Verifying cryptographic signature...\n");
                uint8_t mac[32];
                const uint8_t key[] = "sOS_super_secret_ota_key_2024";
                hmac_sha256(key, 29, bin_data, bin_len, mac);
                char mac_hex[65];
                bin_to_hex(mac, 32, mac_hex);
                int match = 1;
                for (int j = 0; j < 64; j++) {
                    if (mac_hex[j] != sig_data[j]) { match = 0; break; }
                }
                if (!match) {
                    if (!force_update) {
                        kprintf("\n\033[31mCRITICAL ERROR: Signature mismatch! Update rejected.\033[0m\n");
                        kfree(sig_data); kfree(bin_data);
                        goto end_prompt;
                    }
                    kprintf("\n\033[33m[WARNING] Signature mismatch! Proceeding anyway (--force).\033[0m\n");
                }
                kprintf("[4/4] Flashing new kernel to disk...\n");
                extern int fs_write_bin(const char*, uint8_t*, uint32_t);
                if (fs_write_bin("/kernel.bin", bin_data, bin_len)) {
                    kprintf("\033[32mSuccess! Firmware verified and updated.\033[0m\n");
                    kprintf("\nRebooting system in 5 seconds...\n");
                    extern void fs_touch(const char*);
                    fs_touch("/updt.flg");
                    uint32_t start_wait = timer_ticks;
                    while(timer_ticks < start_wait + 500) { __asm__ volatile("hlt"); }
                    outb(0x64, 0xFE);
                    while(1) { __asm__ volatile("cli; hlt"); }
                } else {
                    kprintf("Error: Failed to write kernel to disk.\n");
                }
                kfree(sig_data); kfree(bin_data);
                goto end_prompt;
            } else {
                kprintf("Error: Could not download %s from %s:%d\n", sig_file, host, port);
                goto end_prompt;
            }
        }

        /* Modern OTA update flow via uinstruct */
        while (sig_len > 0 && (sig_data[sig_len - 1] == '\r' || sig_data[sig_len - 1] == '\n' || sig_data[sig_len - 1] == ' ')) {
            sig_len--;
        }
        if (sig_len != 64) {
            kprintf("Error: Invalid signature length (%d bytes). Expected exactly 64.\n", sig_len);
            kfree(sig_data);
            goto end_prompt;
        }

        uint8_t* inst_data = NULL;
        uint32_t inst_len = 0;
        kprintf("[2/3] Downloading %s...\n", inst_file);
        if (!http_get(host, port, inst_file, &inst_data, &inst_len)) {
            kprintf("Error: Could not download %s from %s:%d\n", inst_file, host, port);
            kfree(sig_data);
            goto end_prompt;
        }

        kprintf("[3/3] Verifying instructions cryptographic signature...\n");
        uint8_t mac[32];
        const uint8_t key[] = "sOS_super_secret_ota_key_2024";
        hmac_sha256(key, 29, inst_data, inst_len, mac);
        char mac_hex[65];
        bin_to_hex(mac, 32, mac_hex);

        int match = 1;
        for (int j = 0; j < 64; j++) {
            if (mac_hex[j] != sig_data[j]) { match = 0; break; }
        }

        if (!match) {
            if (!force_update) {
                kprintf("\n\033[31mCRITICAL ERROR: Signature mismatch on %s! Update rejected.\033[0m\n", inst_file);
                kprintf("The instructions file is corrupt, unsigned, or has been tampered with.\n");
                kfree(sig_data);
                kfree(inst_data);
                goto end_prompt;
            }
            kprintf("\n\033[33m[WARNING] Signature mismatch! Proceeding anyway (--force).\033[0m\n");
        } else {
            kprintf("[+] Instructions signature verified successfully.\n");
        }
        kfree(sig_data);

        char* inst_str = (char*)kmalloc(inst_len + 1);
        if (!inst_str) {
            kprintf("Error: Out of memory for instructions.\n");
            kfree(inst_data);
            goto end_prompt;
        }
        for (uint32_t i = 0; i < inst_len; i++) inst_str[i] = (char)inst_data[i];
        inst_str[inst_len] = '\0';
        kfree(inst_data);

        kprintf("\n========================================\n");
        kprintf("     Executing Update Instructions      \n");
        kprintf("========================================\n");

        ota_in_progress = 1;
        ota_force_mode = force_update;
        ota_error_occurred = 0;

        int cmd_count = 0;
        int error = 0;
        char* p = inst_str;

        while (*p != '\0') {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ';') p++;
            if (*p == '\0') break;

            if (*p == '#' || (*p == '/' && *(p + 1) == '/')) {
                while (*p && *p != '\n') p++;
                continue;
            }

            char single_cmd[256];
            int c_idx = 0;
            while (*p != '\0' && *p != ';' && *p != '\n' && *p != '\r') {
                if (c_idx < 255) single_cmd[c_idx++] = *p;
                p++;
            }
            single_cmd[c_idx] = '\0';

            while (c_idx > 0 && (single_cmd[c_idx - 1] == ' ' || single_cmd[c_idx - 1] == '\t')) {
                single_cmd[--c_idx] = '\0';
            }
            if (c_idx == 0) continue;

            /* Variable substitution: replace [ip], [server], $IP, $SERVER with ota_server_str */
            char expanded_cmd[256];
            int e_idx = 0;
            for (int i = 0; single_cmd[i] != '\0' && e_idx < 255; ) {
                if (single_cmd[i] == '[' && (
                    (single_cmd[i+1] == 'i' || single_cmd[i+1] == 'I') &&
                    (single_cmd[i+2] == 'p' || single_cmd[i+2] == 'P') &&
                    single_cmd[i+3] == ']')) {
                    for (int s = 0; ota_server_str[s] != '\0' && e_idx < 255; s++) {
                        expanded_cmd[e_idx++] = ota_server_str[s];
                    }
                    i += 4;
                } else if (single_cmd[i] == '[' && (
                    (single_cmd[i+1] == 's' || single_cmd[i+1] == 'S') &&
                    (single_cmd[i+2] == 'e' || single_cmd[i+2] == 'E') &&
                    (single_cmd[i+3] == 'r' || single_cmd[i+3] == 'R') &&
                    (single_cmd[i+4] == 'v' || single_cmd[i+4] == 'V') &&
                    (single_cmd[i+5] == 'e' || single_cmd[i+5] == 'E') &&
                    (single_cmd[i+6] == 'r' || single_cmd[i+6] == 'R') &&
                    single_cmd[i+7] == ']')) {
                    for (int s = 0; ota_server_str[s] != '\0' && e_idx < 255; s++) {
                        expanded_cmd[e_idx++] = ota_server_str[s];
                    }
                    i += 8;
                } else {
                    expanded_cmd[e_idx++] = single_cmd[i++];
                }
            }
            expanded_cmd[e_idx] = '\0';

            kprintf("\n[OTA %d] %s\n", cmd_count + 1, expanded_cmd);

            execute_command_with_redirection(expanded_cmd, 0);

            if (ota_error_occurred) {
                error = 1;
                break;
            }
            cmd_count++;
        }

        kfree(inst_str);
        ota_in_progress = 0;

        if (error) {
            kprintf("\n\033[31mCRITICAL ERROR: OTA Update aborted due to errors!\033[0m\n");
            goto end_prompt;
        }

        if (cmd_count == 0) {
            kprintf("\n[WARNING] No executable commands found in update instructions.\n");
            goto end_prompt;
        }

        kprintf("\n========================================\n");
        kprintf("\033[32m  %d UPDATE INSTRUCTION(S) APPLIED!\033[0m\n", cmd_count);
        kprintf("========================================\n");
        kprintf("\nRebooting system in 5 seconds...\n");

        extern void fs_touch(const char*);
        fs_touch("/updt.flg");

        uint32_t start_wait = timer_ticks;
        while(timer_ticks < start_wait + 500) { __asm__ volatile("hlt"); }

        outb(0x64, 0xFE);
        while(1) { __asm__ volatile("cli; hlt"); }
    }
    else if (strcmp(cmd, "lock") == 0) {
        if (is_gui_mode) {
            gui_lock_screen();
            goto end_prompt;
        } else {
            clear_terminal();
            logout_and_login("Session locked.");
            return;
        }
    }
    else if (strcmp(cmd, "logout") == 0) {
        if (is_gui_mode) {
            gui_logout_to_login();
            return;
        } else if (is_graphics_mode && !boot_text_mode) {
            clear_terminal();
            reset_session_state();
            gui_boot_login();
            return;
        } else {
            clear_terminal();
            logout_and_login("Logged out.");
            return;
        }
    }
    else if (strcmp(cmd, "startgui") == 0 || strcmp(cmd, "desktop") == 0) {
        if (!is_graphics_mode) {
            kprintf("Error: VBE graphical framebuffer mode is required for GUI.\n");
        } else if (is_gui_mode) {
            kprintf("GUI mode is already active.\n");
        } else {
            gui_start();
        }
    }
    else if (strcmp(cmd, "crash") == 0) {
        /* Triggers Exception 14 (Page Fault) by dereferencing an unmapped address */
        volatile int* trap = (int*)0xDEADBEEF;
        *trap = 0xDEAD; 
    }
    else {
        /* Check if cmd is an executable ELF binary */
        char possible_file[128];
        int found = resolve_binary_path(cmd, possible_file, sizeof(possible_file));

        if (found) {
            launch_user_binary(possible_file, is_bg);
        } else {
            kprintf("Unknown command: '%s'\n", cmd);
            const char* suggest_cmd = NULL;
            /* Usage of global variable system_commands */
            for (unsigned int i = 0; i < num_system_commands; i++) {
                if (edit_distance_is_one(cmd, system_commands[i])) {
                    suggest_cmd = system_commands[i];
                    break;
                }
            }
            if (suggest_cmd != NULL) {
                kprintf("Did you mean '%s'?\n", suggest_cmd);
            }
        }
    }

end_prompt:
    (void)0;
}

static void execute_command_with_redirection(char* stage_cmd, int is_bg) {
    char clean_cmd[256];
    char in_file[128] = {0};
    char out_file[128] = {0};
    int out_append = 0;
    int ci = 0;
    int i = 0;

    while (stage_cmd[i] != '\0') {
        if (stage_cmd[i] == '<') {
            i++;
            while (stage_cmd[i] == ' ') i++;
            int fi = 0;
            while (stage_cmd[i] != '\0' && stage_cmd[i] != ' ' && stage_cmd[i] != '>' && stage_cmd[i] != '<') {
                if (fi < 127) in_file[fi++] = stage_cmd[i];
                i++;
            }
            in_file[fi] = '\0';
        } else if (stage_cmd[i] == '>') {
            i++;
            if (stage_cmd[i] == '>') {
                out_append = 1;
                i++;
            } else {
                out_append = 0;
            }
            while (stage_cmd[i] == ' ') i++;
            int fi = 0;
            while (stage_cmd[i] != '\0' && stage_cmd[i] != ' ' && stage_cmd[i] != '>' && stage_cmd[i] != '<') {
                if (fi < 127) out_file[fi++] = stage_cmd[i];
                i++;
            }
            out_file[fi] = '\0';
        } else {
            if (ci < 255) clean_cmd[ci++] = stage_cmd[i];
            i++;
        }
    }
    clean_cmd[ci] = '\0';

    int saved_in = -1;
    int saved_out = -1;

    if (in_file[0] != '\0') {
        int in_fd = (int)syscall_handler(18, (uint32_t)in_file, O_RDONLY, 0, NULL);
        if (in_fd < 0) {
            kprintf("Error: Cannot open input file '%s'.\n", in_file);
            return;
        }
        saved_in = shell_dup_fd(0);
        syscall_handler(21, (uint32_t)in_fd, 0, 0, NULL);
        syscall_handler(17, (uint32_t)in_fd, 0, 0, NULL);
    }

    if (out_file[0] != '\0') {
        uint32_t out_flags = O_WRONLY | O_CREAT | (out_append ? O_APPEND : O_TRUNC);
        int out_fd = (int)syscall_handler(18, (uint32_t)out_file, out_flags, 0, NULL);
        if (out_fd < 0) {
            if (saved_in >= 0) {
                syscall_handler(21, (uint32_t)saved_in, 0, 0, NULL);
                syscall_handler(17, (uint32_t)saved_in, 0, 0, NULL);
            }
            kprintf("Error: Cannot open output file '%s'.\n", out_file);
            return;
        }
        saved_out = shell_dup_fd(1);
        syscall_handler(21, (uint32_t)out_fd, 1, 0, NULL);
        syscall_handler(17, (uint32_t)out_fd, 0, 0, NULL);
    }

    execute_single_command(clean_cmd, is_bg);

    if (saved_out >= 0) {
        syscall_handler(21, (uint32_t)saved_out, 1, 0, NULL);
        syscall_handler(17, (uint32_t)saved_out, 0, 0, NULL);
    }
    if (saved_in >= 0) {
        syscall_handler(21, (uint32_t)saved_in, 0, 0, NULL);
        syscall_handler(17, (uint32_t)saved_in, 0, 0, NULL);
    }
}

typedef struct {
    char cmd[256];
} pipeline_stage_args_t;

static void pipeline_stage_entry(pipeline_stage_args_t* args) {
    char cmd[256];
    custom_strcpy(cmd, args->cmd);
    kfree(args);

    execute_command_with_redirection(cmd, 0);
    kill_current_task();
}

static int create_pipeline_stage_task(const char* stage_cmd, vfs_node_t* in_node, vfs_node_t* out_node, int is_bg) {
    pipeline_stage_args_t* args = (pipeline_stage_args_t*)kmalloc(sizeof(pipeline_stage_args_t));
    if (!args) return -1;
    custom_strcpy(args->cmd, stage_cmd);

    uint32_t eflags = irq_save_disable();
    int id = -1;
    for (int i = 1; i < IDLE_TASK_ID; i++) {
        if (tasks[i].state == 0) {
            id = i;
            tasks[i].state = 5; /* TASK_INITIALIZING */
            break;
        }
    }
    irq_restore(eflags);

    if (id == -1) {
        kfree(args);
        return -1;
    }

    uint32_t* stack = (uint32_t*)alloc_kernel_stack(id);
    if (!stack) {
        tasks[id].state = 0;
        kfree(args);
        return -1;
    }

    uint32_t* top = (uint32_t*)((uint32_t)stack + KERNEL_STACK_SIZE);
    *(--top) = (uint32_t)args;
    *(--top) = 0;
    *(--top) = 0x202;
    *(--top) = 0x08;
    *(--top) = (uint32_t)pipeline_stage_entry;

    for (int i = 0; i < 8; i++) *(--top) = 0;
    *(--top) = 0x10; *(--top) = 0x10; *(--top) = 0x10; *(--top) = 0x10;

    tasks[id].esp = (uint32_t)top;
    tasks[id].kernel_esp = (uint32_t)stack + KERNEL_STACK_SIZE;
    tasks[id].kernel_stack = (void*)stack;
    tasks[id].user_stack = NULL;
    tasks[id].code_page = NULL;
    tasks[id].id = id;
    tasks[id].uid = get_active_uid();
    tasks[id].page_directory = kernel_page_directory;
    tasks[id].prog_break = 0;
    tasks[id].waiting_on = NULL;
    tasks[id].wait_node.task = &tasks[id];
    tasks[id].wait_node.next = NULL;
    tasks[id].is_background = is_bg ? 1 : 0;

    init_task_fds(&tasks[id]);
    if (in_node) {
        in_node->ref_count++;
        tasks[id].open_files[0].is_used = 1;
        tasks[id].open_files[0].type = TYPE_PIPE;
        tasks[id].open_files[0].flags = O_RDONLY;
        tasks[id].open_files[0].offset = 0;
        tasks[id].open_files[0].node = in_node;
    }
    if (out_node) {
        out_node->ref_count++;
        tasks[id].open_files[1].is_used = 1;
        tasks[id].open_files[1].type = TYPE_PIPE;
        tasks[id].open_files[1].flags = O_WRONLY;
        tasks[id].open_files[1].offset = 0;
        tasks[id].open_files[1].node = out_node;
    }

    tasks[id].state = 2; /* READY */
    return id;
}

static void execute_pipeline(char** stages, int num_stages, int is_bg) {
    vfs_node_t* pipe_r[7] = {0};
    vfs_node_t* pipe_w[7] = {0};
    int num_pipes = num_stages - 1;

    for (int i = 0; i < num_pipes; i++) {
        if (vfs_create_pipe(&pipe_r[i], &pipe_w[i]) < 0) {
            kprintf("Error: Failed to create pipe.\n");
            for (int j = 0; j < i; j++) {
                vfs_close(pipe_r[j]);
                vfs_close(pipe_w[j]);
            }
            return;
        }
    }

    int pids[8];
    for (int s = 0; s < num_stages; s++) {
        vfs_node_t* in_node = (s > 0) ? pipe_r[s - 1] : NULL;
        vfs_node_t* out_node = (s < num_stages - 1) ? pipe_w[s] : NULL;
        pids[s] = create_pipeline_stage_task(stages[s], in_node, out_node, is_bg);
        if (pids[s] < 0) {
            kprintf("Error: Failed to spawn pipeline stage %d.\n", s);
        }
    }

    /* Parent drops its references to all pipe ends */
    for (int i = 0; i < num_pipes; i++) {
        vfs_close(pipe_r[i]);
        vfs_close(pipe_w[i]);
    }

    /* Parent waits for all children if foreground */
    if (!is_bg) {
        for (int s = 0; s < num_stages; s++) {
            if (pids[s] > 0) {
                sys_waitpid(pids[s], NULL, 0);
            }
        }
    } else {
        kprintf("[Pipeline launched in background]\n");
    }
}

void execute_command() {
    shell_input_enabled = 0;

    /* --- SECURITY AND '&' WILDCARD DETECTION --- */
    int is_bg = 0;
    int cmd_len = 0;
    while (cmd_buffer[cmd_len]) cmd_len++;

    /* Remove spaces at the end of the buffer (Trim) */
    int last_idx = cmd_len - 1;
    while (last_idx >= 0 && cmd_buffer[last_idx] == ' ') {
        last_idx--;
    }
    cmd_buffer[last_idx + 1] = '\0';

    /* Check if the last character is a '&' */
    cmd_len = last_idx + 1;
    if (cmd_len > 0 && cmd_buffer[cmd_len - 1] == '&') {
        is_bg = 1;
        cmd_buffer[cmd_len - 1] = '\0';
        last_idx = cmd_len - 2;
        while (last_idx >= 0 && cmd_buffer[last_idx] == ' ') {
            last_idx--;
        }
        cmd_buffer[last_idx + 1] = '\0';
    }

    char full_line[256];
    custom_strcpy(full_line, cmd_buffer);

    /* Split pipeline stages on '|' */
    char* stages[8];
    int num_stages = 0;
    stages[num_stages++] = full_line;
    for (int i = 0; full_line[i] != '\0' && num_stages < 8; i++) {
        if (full_line[i] == '|') {
            full_line[i] = '\0';
            stages[num_stages++] = &full_line[i + 1];
        }
    }

    if (num_stages == 1) {
        execute_command_with_redirection(stages[0], is_bg);
    } else {
        execute_pipeline(stages, num_stages, is_bg);
    }

    if (session_reset) {
        return;
    }

    kbd_buf_clear();
    cmd_idx = 0; 
    cmd_buffer[0] = '\0';
    cursor_pos = 0;       /* Cleans up cursor position */
    history_index = -1;   /* Cleans up history */
    kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m ", current_user, get_current_path(), current_uid == 0 ? '#' : '$');
    shell_input_enabled = 1; /* Reactivates shell input */
}

void print_shell_prompt(void) {
    kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m ", current_user, get_current_path(), current_uid == 0 ? '#' : '$');
    for (int i = 0; i < cmd_idx; i++) {
        kputc(cmd_buffer[i]);
    }
}

static int cmdline_has_flag(const char* cmdline, const char* token) {
    if (!cmdline || !token) return 0;
    int tlen = 0;
    while (token[tlen]) tlen++;
    if (tlen == 0) return 0;

    int i = 0;
    while (cmdline[i]) {
        while (cmdline[i] == ' ' || cmdline[i] == '\t') i++;
        if (!cmdline[i]) break;
        int start = i;
        while (cmdline[i] && cmdline[i] != ' ' && cmdline[i] != '\t') i++;
        if (i - start == tlen && strncmp(cmdline + start, token, (uint32_t)tlen) == 0) {
            return 1;
        }
    }
    return 0;
}

void system_reboot(void) {
    for (volatile int i = 0; i < 100000000; i++);
    outb(0x64, 0xFE);
    outb(0x92, 0x01);
    outb(0xCF9, 0x06);
    kprintf("\nReboot failed. You can safely turn off your computer.\n");
    while (1) { __asm__ volatile("cli; hlt"); }
}

void system_shutdown(void) {
    for (volatile int i = 0; i < 100000000; i++);
    outw(0x4004, 0x3400);
    outw(0x604, 0x2000);
    outw(0xB004, 0x2000);
    kprintf("\nPower off failed. You can safely turn off your computer.\n");
    while (1) { __asm__ volatile("cli; hlt"); }
}

void reset_session_state(void) {
    uint32_t eflags = irq_save_disable();
    shell_input_enabled = 0;
    kbd_buf_clear();
    session_reset = 1;
    cmd_idx = 0;
    cmd_buffer[0] = '\0';
    cursor_pos = 0;
    history_index = -1;
    cmd_ready = 0;
    current_uid = 0;
    custom_strcpy(current_user, "root");

    /* Terminate active Ring 3 user processes owned by the ending session */
    for (int i = 1; i < IDLE_TASK_ID; i++) {
        if (i == current_task) continue;
        if (tasks[i].state != 0 && tasks[i].state != 3 &&
            (tasks[i].page_directory != kernel_page_directory || tasks[i].code_page != NULL)) {
            terminate_task(i);
        }
    }
    irq_restore(eflags);

    fs_cd("/");
    wake_up(&exit_queue);
    wake_up(&console_queue);
}

void complete_user_login(const char* username, uint8_t uid) {
    current_uid = uid;
    custom_strcpy(current_user, username);

    /* Temporarily elevate to root so permission checks allow home dir setup from any task */
    uint8_t prev_task_uid = (current_task > 0) ? tasks[current_task].uid : 0;
    current_uid = 0;
    if (current_task > 0) {
        tasks[current_task].uid = 0;
    }
    fs_chown("/home", 8);
    fs_chmod("/home", 0x40);
    if (uid != 0) {
        char home_dir[64] = "/home/";
        int hi = 6;
        for (int i = 0; username[i] && hi < 60; i++) home_dir[hi++] = username[i];
        home_dir[hi] = '\0';
        fs_chown(home_dir, uid);
        fs_chmod(home_dir, 0x30);
    }
    current_uid = uid;
    if (current_task > 0) {
        tasks[current_task].uid = prev_task_uid;
    }

    if (uid != 0) {
        char home_dir[64] = "/home/";
        int hi = 6;
        for (int i = 0; username[i] && hi < 60; i++) home_dir[hi++] = username[i];
        home_dir[hi] = '\0';
        fs_cd(home_dir);
    } else {
        fs_cd("/");
    }
}

void logout_and_login(const char* message) {
    is_logging_out = 1;
    reset_session_state();
    gui_logout_requested = 0;

    if (message != NULL) {
        kprintf("%s\n", message);
    }

    /* Infinite login */
    while (1) {
        char user[32] = {0}; char pass[32] = {0}; uint8_t uid;
        kprintf("login: ");
        kernel_gets(user, 32, 0, 0);

        kprintf("password: ");
        kernel_gets(pass, 32, 1, 1);

        char real_pass[32] = {0};
        if (get_user_info(user, real_pass, &uid) && check_password(pass, real_pass)) {
            complete_user_login(user, uid);
            kprintf("\nWelcome, %s!\n", current_user);
            kprintf("Type 'help' for a list of available commands.\n");
            break;
        } else {
            kprintf("\nLogin incorrect.\n\n");
        }
    }

    is_logging_out = 0; /* Deactivate the flag */

    kprintf("\033[32m%s@sOS\033[0m \033[34m%s\033[0m\033[33m%c\033[0m ", current_user, get_current_path(), current_uid == 0 ? '#' : '$');
    shell_input_enabled = 1;
}

void kernel_main(uint32_t magic, uint32_t mb_info_addr) {

    kprintf("========================================\n[INFO] Starting sOS...\n");

    init_gdt(); kprintf("[INFO] GDT OK\n");
    init_idt(); kprintf("[INFO] IDT OK (Exceptions OK)\n");
    init_pic(); kprintf("[INFO] PIC Reprogrammation OK\n");
    init_serial();

    /* VARIABLES TO HOLD VIDEO INFO */
    uint64_t fb_addr = 0;
    uint32_t fb_width = 0, fb_height = 0, fb_pitch = 0;
    uint8_t fb_bpp = 0;

    if (magic == 0x2BADB002) {
        struct multiboot_info* mbi = (struct multiboot_info*)mb_info_addr;
        if (mbi->flags & 0x01) total_ram_kb = mbi->mem_lower + mbi->mem_upper;

        if ((mbi->flags & (1 << 2)) && mbi->cmdline != 0) {
            const char* cmdline = (const char*)mbi->cmdline;
            if (cmdline_has_flag(cmdline, "text") ||
                cmdline_has_flag(cmdline, "nogui") ||
                cmdline_has_flag(cmdline, "textlogin")) {
                boot_text_mode = 1;
            }
        }
        
        /* BIT 12 indicates that Framebuffer info is provided */
        if (mbi->flags & (1 << 12)) { 
            fb_addr = mbi->framebuffer_addr;
            fb_width = mbi->framebuffer_width;
            fb_height = mbi->framebuffer_height;
            fb_pitch = mbi->framebuffer_pitch;
            fb_bpp = mbi->framebuffer_bpp;
        }
    }

    if (total_ram_kb > 0) {
        init_pmm(total_ram_kb); kprintf("[INFO] PMM OK\n");
        init_paging(); kprintf("[INFO] Paging OK\n");
    }

    /* INITIALIZE GRAPHICS DIRECTLY AFTER PAGING */
    extern void init_graphics(uint32_t, uint32_t, uint32_t, uint32_t, uint8_t);
    init_graphics((uint32_t)fb_addr, fb_width, fb_height, fb_pitch, fb_bpp);
    
    /* We can clear the terminal (which will now clear the graphics screen) */
    clear_terminal();

    init_heap(); kprintf("[INFO] Heap (kmalloc) OK\n");
    init_fs();
    init_vfs();
    init_pit();  kprintf("[INFO] PIT (100 Hz) OK\n");
    init_mouse(); kprintf("[INFO] PS/2 Mouse OK\n");
    init_e1000();
    
    init_multitasking(); kprintf("[INFO] Multitasking OK\n");
    __asm__ volatile("sti");

    /* Request IP from VirtualBox/QEMU DHCP Server only if NIC is present */
    if (e1000_installed) {
        extern void net_dhcp_discover(void);
        net_dhcp_discover();

        /* --- Block OS boot until DHCP completes or times out --- */
        extern uint8_t sOS_ip[4];
        uint32_t timeout = timer_ticks + 300; /* 3 seconds timeout (100 Hz = 300 ticks) */
        while (sOS_ip[0] == 0 && timer_ticks < timeout) {
            __asm__ volatile("hlt"); /* Yield CPU while waiting for network interrupt */
        }

        if (sOS_ip[0] == 0) {
            kprintf("[WARNING] DHCP Timeout! Network might be unavailable.\n");
        }
    } else {
        kprintf("[INFO] Network skipped (No compatible NIC detected).\n");
    }

    kprintf("[INFO] Booting finished without errors!\n");
    kprintf("========================================\n");
    kprintf("         Welcome to SimpleOS v%s\n", SOS_VERSION);
    kprintf("========================================\n\n");
    
    uint8_t* flg_buf = NULL;
    uint32_t flg_size = 0;
    if (fs_load_file("updt.flg", &flg_buf, &flg_size)) {
        kfree(flg_buf);
        extern void fs_rm(const char*, const char*);
        fs_rm("updt.flg", NULL); /* Delete the flag so it only shows once */
        
        kprintf("\033[32m"); /* Switch to Green */
        kprintf("========================================\n");
        kprintf("  SYSTEM UPDATE APPLIED SUCCESSFULLY!   \n");
        kprintf("========================================\n");
        kprintf("\033[0m\n"); /* Reset color */
        
        uint32_t wait_ticks = timer_ticks;
        while(timer_ticks < wait_ticks + 200) { __asm__ volatile("hlt"); }
    }

    if (is_graphics_mode && !boot_text_mode) {
        gui_boot_login();
    } else {
        logout_and_login(NULL);
    }

    while(1) {
        while (!cmd_ready && !gui_logout_requested) {
            sleep_on(&console_queue);
        }
        if (gui_logout_requested) {
            gui_logout_requested = 0;
            if (!is_gui_mode) {
                clear_terminal();
                logout_and_login("Logged out of GUI session.");
            }
            continue;
        }
        session_reset = 0;
        execute_command();
        cmd_ready = 0;
    }
}