#include "system.h"

#define PAGE_SIZE 4096

uint32_t total_ram_kb = 0;

/* --- PMM --- */
uint32_t pmm_bitmap[32768]; 
uint32_t total_pages = 0;

void pmm_mark_used(uint32_t page) { pmm_bitmap[page / 32] |= (1 << (page % 32)); }
void pmm_mark_free(uint32_t page) { pmm_bitmap[page / 32] &= ~(1 << (page % 32)); }
int pmm_is_used(uint32_t page) { return pmm_bitmap[page / 32] & (1 << (page % 32)); }

extern uint32_t _kernel_end;

void init_pmm(uint32_t ram_kb) {
    total_pages = (ram_kb * 1024) / PAGE_SIZE;
    
    /* Prevent overflow if RAM > 4 GB (bitmap limit) */
    if (total_pages > 32768 * 32) {
        total_pages = 32768 * 32;
    }

    /* Cap to 64 MB (16 page tables * 1024 pages) matching kernel identity mapping */
    if (total_pages > 16 * 1024) {
        total_pages = 16 * 1024;
    }
    
    for (int i = 0; i < 32768; i++) pmm_bitmap[i] = 0xFFFFFFFF; 
    for (uint32_t i = 0; i < total_pages; i++) pmm_mark_free(i);

    /* Dynamically reserve all pages used by the kernel (.text, .rodata, .data, .bss) */
    uint32_t reserved_pages = ((uint32_t)&_kernel_end + PAGE_SIZE - 1) / PAGE_SIZE;
    if (reserved_pages < 1024) {
        reserved_pages = 1024; /* Reserve at least the first 4 MB */
    }
    for (uint32_t i = 0; i < reserved_pages; i++) pmm_mark_used(i);
}

void* pmm_alloc_page() {
    uint32_t eflags = irq_save_disable();
    for (uint32_t i = 0; i < total_pages; i++) {
        if (!pmm_is_used(i)) {
            pmm_mark_used(i);
            irq_restore(eflags);
            return (void*)(i * PAGE_SIZE);
        }
    }
    irq_restore(eflags);
    return NULL; 
}

void pmm_free_page(void* ptr) {
    if (!ptr) return;
    uint32_t page = (uint32_t)ptr / PAGE_SIZE;
    if (page >= total_pages) return;
    uint32_t eflags = irq_save_disable();
    pmm_mark_free(page);
    irq_restore(eflags);
}

/* --- PAGING --- */
uint32_t kernel_page_directory[1024] __attribute__((aligned(4096)));
#define NUM_IDENTITY_TABLES 16 /* Identity-maps 64 MB (16 * 4 MB = 64 MB) */
uint32_t first_page_table[NUM_IDENTITY_TABLES][1024] __attribute__((aligned(4096)));
#define KERNEL_KSTACK_BASE   0x12000000U
#define KERNEL_KSTACK_STRIDE 0x00008000U /* 32 KB slot: 4 KB guard + 16 KB stack */
uint32_t kstack_page_table[1024] __attribute__((aligned(4096)));

void init_paging() {
    /* Offline kernel directory initialization in Supervisor mode (0x02) */
    for (int i = 0; i < 1024; i++) kernel_page_directory[i] = 0x02; 
    
    for(int t = 0; t < NUM_IDENTITY_TABLES; t++) {
        for (int i = 0; i < 1024; i++) {
            first_page_table[t][i] = ((t * 4194304) + (i * 4096)) | 0x03;
        }
        kernel_page_directory[t] = ((uint32_t)first_page_table[t]) | 0x03;
    }

    for (int i = 0; i < 1024; i++) kstack_page_table[i] = 0;
    kernel_page_directory[KERNEL_KSTACK_BASE >> 22] = ((uint32_t)kstack_page_table) | 0x03;
    
    uint32_t cr0;
    __asm__ volatile("mov %0, %%cr3":: "r"(kernel_page_directory));
    __asm__ volatile("mov %%cr0, %0": "=r"(cr0));
    cr0 |= 0x80000000;
    __asm__ volatile("mov %0, %%cr0":: "r"(cr0));
}

int map_page_pd(uint32_t* pd, uint32_t virt, uint32_t phys, uint32_t flags) {
    uint32_t pdi = virt >> 22;               
    uint32_t pti = (virt >> 12) & 0x03FF;    
    uint32_t pt_flags = (flags & 0xFFF) | 0x01;

    if (!(pd[pdi] & 0x01)) { 
        uint32_t* new_table = (uint32_t*)pmm_alloc_page();
        if (!new_table) {
            return -1;
        }
        for (int i = 0; i < 1024; i++) new_table[i] = 0;
        /* Intermediate user tables must carry the 0x07 flag */
        pd[pdi] = ((uint32_t)new_table) | pt_flags;
    } else if (pt_flags & 0x04) {
        pd[pdi] |= 0x04;
    }

    uint32_t* table = (uint32_t*)(pd[pdi] & 0xFFFFF000);
    table[pti] = (phys & 0xFFFFF000) | pt_flags;

    __asm__ volatile("invlpg (%0)" ::"r" (virt) : "memory");
    return 0;
}

void unmap_page_pd(uint32_t* pd, uint32_t virt) {
    if (!pd) return;
    uint32_t pdi = virt >> 22;
    uint32_t pti = (virt >> 12) & 0x03FF;
    if (!(pd[pdi] & 0x01)) return;
    uint32_t* table = (uint32_t*)(pd[pdi] & 0xFFFFF000);
    table[pti] = 0;
    __asm__ volatile("invlpg (%0)" ::"r" (virt) : "memory");
}

uint32_t virt_to_phys_pd(uint32_t* pd, uint32_t virt) {
    if (!pd) return 0;
    uint32_t pdi = virt >> 22;
    uint32_t pti = (virt >> 12) & 0x03FF;
    if (!(pd[pdi] & 0x01)) return 0;
    uint32_t* table = (uint32_t*)(pd[pdi] & 0xFFFFF000);
    if (!(table[pti] & 0x01)) return 0;
    return (table[pti] & 0xFFFFF000) | (virt & 0x0FFF);
}

int map_page(uint32_t virt, uint32_t phys) {
    return map_page_pd(kernel_page_directory, virt, phys, 0x03);
}

void* alloc_kernel_stack(int task_id) {
    if (task_id < 0 || task_id >= MAX_TASKS) return NULL;
    uint32_t slot_base = KERNEL_KSTACK_BASE + ((uint32_t)task_id * KERNEL_KSTACK_STRIDE);
    uint32_t stack_base = slot_base + PAGE_SIZE; /* Guard page at slot_base remains unmapped */
    uint32_t num_pages = KERNEL_STACK_SIZE / PAGE_SIZE;

    unmap_page_pd(kernel_page_directory, slot_base);

    for (uint32_t i = 0; i < num_pages; i++) {
        void* phys = pmm_alloc_page();
        if (!phys) {
            for (uint32_t j = 0; j < i; j++) {
                uint32_t v = stack_base + j * PAGE_SIZE;
                uint32_t p = virt_to_phys_pd(kernel_page_directory, v);
                unmap_page_pd(kernel_page_directory, v);
                if (p) pmm_free_page((void*)p);
            }
            return NULL;
        }
        if (map_page_pd(kernel_page_directory, stack_base + i * PAGE_SIZE, (uint32_t)phys, 0x03) < 0) {
            pmm_free_page(phys);
            for (uint32_t j = 0; j < i; j++) {
                uint32_t v = stack_base + j * PAGE_SIZE;
                uint32_t p = virt_to_phys_pd(kernel_page_directory, v);
                unmap_page_pd(kernel_page_directory, v);
                if (p) pmm_free_page((void*)p);
            }
            return NULL;
        }
    }

    return (void*)stack_base;
}

void free_kernel_stack(void* stack_base) {
    if (!stack_base) return;
    uint32_t base = (uint32_t)stack_base;
    if (base < KERNEL_KSTACK_BASE || base >= KERNEL_KSTACK_BASE + (MAX_TASKS * KERNEL_KSTACK_STRIDE)) {
        return;
    }
    uint32_t num_pages = KERNEL_STACK_SIZE / PAGE_SIZE;
    for (uint32_t i = 0; i < num_pages; i++) {
        uint32_t v = base + i * PAGE_SIZE;
        uint32_t p = virt_to_phys_pd(kernel_page_directory, v);
        unmap_page_pd(kernel_page_directory, v);
        if (p) pmm_free_page((void*)p);
    }
}

/* --- HEAP --- */
/* Addition of an integrity signature Magic Number */
#define HEAP_MAGIC 0xDEADBEEF
#define KERNEL_HEAP_START 0x10000000 /* Safe kernel virtual address (256 MB mark) */
#define KERNEL_HEAP_SIZE  (1024 * 1024 * 16) /* 16 MB Heap for GUI window surfaces */

typedef struct heap_block {
    uint32_t magic;
    size_t size; 
    uint8_t is_free; 
    struct heap_block *next;
} heap_block_t;

heap_block_t *heap_head = NULL;

void init_heap() {
    uint32_t heap_start = KERNEL_HEAP_START;
    uint32_t heap_size = KERNEL_HEAP_SIZE;
    
    /* Dynamically allocate and map the physical pages to our virtual heap */
    for (uint32_t i = 0; i < heap_size; i += 4096) {
        void* phys = pmm_alloc_page();
        if (!phys || map_page(heap_start + i, (uint32_t)phys) < 0) {
            if (phys) pmm_free_page(phys);
            heap_size = i;
            break;
        }
    }
    
    heap_head = (heap_block_t*)heap_start;
    heap_head->magic = HEAP_MAGIC;
    heap_head->size = heap_size - sizeof(heap_block_t);
    heap_head->is_free = 1; 
    heap_head->next = NULL;
}

void* kmalloc(size_t size) {
    if (size == 0) size = 16;
    if (size > (size_t)-16) return NULL;
    size = (size + 15) & ~(size_t)15;

    uint32_t eflags = irq_save_disable(); /* Disable interrupts safely */
    heap_block_t *curr = heap_head;
    while (curr != NULL) {
        if (curr->magic != HEAP_MAGIC) {
            kprintf("\n[KERNEL PANIC] Heap corruption detected in kmalloc! Block at %x has bad magic %x\n", curr, curr->magic);
            while(1) { __asm__ volatile("cli; hlt"); }
        }

        if (curr->is_free && curr->size >= size) {
            if (curr->size - size >= sizeof(heap_block_t) + 16) {
                heap_block_t *new_block = (heap_block_t*)((uint8_t*)curr + sizeof(heap_block_t) + size);
                new_block->magic = HEAP_MAGIC;
                new_block->is_free = 1; 
                new_block->size = curr->size - size - sizeof(heap_block_t);
                new_block->next = curr->next;
                curr->next = new_block; 
                curr->size = size;
            }
            curr->is_free = 0; 
            irq_restore(eflags);
            return (void*)((uint8_t*)curr + sizeof(heap_block_t));
        }
        curr = curr->next;
    }
    irq_restore(eflags);
    return NULL; 
}

void kfree(void* ptr) {
    if (!ptr) return;
    uint32_t eflags = irq_save_disable(); /* Disable interrupts safely */
    heap_block_t *block = (heap_block_t*)((uint8_t*)ptr - sizeof(heap_block_t));
    
    if (block->magic != HEAP_MAGIC) {
        kprintf("\n[KERNEL PANIC] Heap corruption detected in kfree! Block at %x has bad magic %x\n", block, block->magic);
        while(1) { __asm__ volatile("cli; hlt"); }
    }

    if (block->is_free) {
        kprintf("\n[WARNING] Double free detected at %x! Ignoring operation.\n", ptr);
        irq_restore(eflags);
        return;
    }

    block->is_free = 1;
    heap_block_t *curr = heap_head;
    while (curr != NULL) {
        if (curr->magic != HEAP_MAGIC) {
            kprintf("\n[KERNEL PANIC] Heap corruption detected during merge! Block at %x has bad magic %x\n", curr, curr->magic);
            while(1) { __asm__ volatile("cli; hlt"); }
        }
        if (curr->is_free && curr->next != NULL) {
            if (curr->next->magic != HEAP_MAGIC) {
                kprintf("\n[KERNEL PANIC] Heap corruption detected during merge! Block at %x has bad magic %x\n", curr->next, curr->next->magic);
                while(1) { __asm__ volatile("cli; hlt"); }
            }
            if (curr->next->is_free) {
                curr->size += sizeof(heap_block_t) + curr->next->size;
                curr->next = curr->next->next;
                continue;
            }
        }
        curr = curr->next;
    }
    irq_restore(eflags);
}

void get_pmm_stats(uint32_t* out_total_kb, uint32_t* out_used_kb, uint32_t* out_free_kb) {
    uint32_t eflags = irq_save_disable();
    uint32_t used_pages = 0;
    for (uint32_t i = 0; i < total_pages; i++) {
        if (pmm_is_used(i)) used_pages++;
    }
    uint32_t pages = total_pages;
    irq_restore(eflags);
    if (out_total_kb) *out_total_kb = (pages * PAGE_SIZE) / 1024;
    if (out_used_kb) *out_used_kb = (used_pages * PAGE_SIZE) / 1024;
    if (out_free_kb) *out_free_kb = ((pages > used_pages ? pages - used_pages : 0) * PAGE_SIZE) / 1024;
}

void get_heap_stats(uint32_t* out_total_bytes, uint32_t* out_used_bytes, uint32_t* out_free_bytes) {
    uint32_t eflags = irq_save_disable();
    uint32_t total = KERNEL_HEAP_SIZE;
    uint32_t used = 0;
    uint32_t free_b = 0;
    heap_block_t* curr = heap_head;
    while (curr != NULL && curr->magic == HEAP_MAGIC) {
        if (curr->is_free) free_b += curr->size;
        else used += curr->size;
        curr = curr->next;
    }
    irq_restore(eflags);
    if (out_total_bytes) *out_total_bytes = total;
    if (out_used_bytes) *out_used_bytes = used;
    if (out_free_bytes) *out_free_bytes = free_b;
}