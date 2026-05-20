
/* General headers */
#include <linux/kthread.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/skbuff.h>
#include <linux/freezer.h>
#include <linux/mutex.h>
#include <linux/cdev.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/highmem.h>
#include <asm/pgtable.h>
#include <asm/tlbflush.h>
#include <linux/vmalloc.h>
#include <asm/pgalloc.h>

/* File IO-related headers */
#include <linux/fs.h>
#include <linux/bio.h>
#include <asm/uaccess.h>
#include <linux/buffer_head.h>
#include <linux/blkdev.h>

/* Sleep and timer headers */
#include <linux/hrtimer.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/sched/types.h>
#include <linux/pci.h>

#include "../common.h"
#include "memalloc-common.h"

/* Simple licensing stuff */
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Anjali Reddy Suluguri");
MODULE_DESCRIPTION("Project 4, CSE 330 Fall 2025");
MODULE_VERSION("0.01");

#define DEVICE_NAME "memalloc"
#define CLASS_NAME "memalloc_class"

static int major_number;
static struct class *memalloc_class = NULL;
static struct device *memalloc_device = NULL;

bool is_address_mapped(unsigned long addr);

/* Calls which start and stop the ioctl teardown */
bool memalloc_ioctl_init(void);
void memalloc_ioctl_teardown(void);

/* Project 2 Solution Variable/Struct Declarations */
#define MAX_PAGES 4096
#define MAX_ALLOCATIONS 100

static int total_pages_allocated = 0;
static int total_alloc_requests = 0;

#if defined(CONFIG_X86_64)
#define PAGE_PERMS_RW PAGE_SHARED
#define PAGE_PERMS_R PAGE_READONLY
#else
#define PAGE_PERMS_RW __pgprot(_PAGE_DEFAULT | PTE_USER | PTE_NG | PTE_PXN | PTE_UXN | PTE_WRITE)
#define PAGE_PERMS_R __pgprot(_PAGE_DEFAULT | PTE_USER | PTE_NG | PTE_PXN | PTE_UXN | PTE_RDONLY)
#endif

struct alloc_info alloc_req;
struct free_info free_req;

/* Init and Exit functions */
static int __init memalloc_module_init(void)
{
    printk("Hello from the memalloc module!\n");
    if (!memalloc_ioctl_init())
    {
        printk("Failed to initialize ioctl\n");
        return -1;
    }

    return 0;
}

static void __exit memalloc_module_exit(void)
{
    /* Teardown IOCTL */
    memalloc_ioctl_teardown();
    printk("Goodbye from the memalloc module!\n");
}

/* IOCTL handler for vmod. */
static long memalloc_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    switch (cmd)
    {
    case ALLOCATE:
        if (copy_from_user(&alloc_req, (void __user *)arg, sizeof(alloc_req)))
        {
            return -EFAULT;
        }

        if (total_alloc_requests >= MAX_ALLOCATIONS)
        {
            printk("Exceeded max allocation requests: %d\n", total_alloc_requests);
            return -3;
        }

        if (total_pages_allocated + alloc_req.num_pages > MAX_PAGES)
        {
            printk("Exceeded max page allocation: requested %d, already allocated %d\n",
                   alloc_req.num_pages, total_pages_allocated);
            return -2;
        }

        unsigned long base = alloc_req.vaddr;
        int num_pages = alloc_req.num_pages;
        bool write = alloc_req.write;

        struct mm_struct *mm = current->mm;

        for (int i = 0; i < num_pages; i++)
        {
            unsigned long addr = base + i * PAGE_SIZE;

            if (is_address_mapped(addr))
            {
                printk("Address 0x%lx already mapped\n", addr);
                return -1;
            }

            pgd_t *pgd = pgd_offset(mm, addr);
            if (pgd_none(*pgd))
                return -EFAULT;

            p4d_t *p4d = p4d_offset(pgd, addr);
            if (p4d_none(*p4d))
            {
                memalloc_pud_alloc(p4d, addr);
                p4d = p4d_offset(pgd, addr);
            }

            pud_t *pud = pud_offset(p4d, addr);
            if (pud_none(*pud))
            {
                memalloc_pmd_alloc(pud, addr);
                pud = pud_offset(p4d, addr);
            }

            pmd_t *pmd = pmd_offset(pud, addr);
            if (pmd_none(*pmd))
            {
                memalloc_pte_alloc(pmd, addr);
                pmd = pmd_offset(pud, addr);
            }

            pte_t *pte = pte_offset_kernel(pmd, addr);
            if (!pte)
                return -EFAULT;

            void *vpage = (void *)get_zeroed_page(GFP_KERNEL_ACCOUNT);
            if (!vpage)
            {
                printk("Failed to get page from freelist\n");
                return -ENOMEM;
            }
            unsigned long paddr = __pa(vpage);
            pgprot_t perms = write ? PAGE_PERMS_RW : PAGE_PERMS_R;

            set_pte_at(mm, addr, pte, pfn_pte(paddr >> PAGE_SHIFT, perms));
        }

        total_pages_allocated += num_pages;
        total_alloc_requests++;

        printk("Successfully allocated %d pages at 0x%lx\n", num_pages, base);
        return 0;

    case FREE:
        /* free allocated pages */
        if (copy_from_user(&free_req, (void __user *)arg, sizeof(free_req)))
        {
            return -EFAULT;
        }
        printk("IOCTL: free(%lx)\n", free_req.vaddr);
        break;

    default:
        printk("Error: incorrect IOCTL command.\n");
        return -1;
    }
    return 0;
}

/* Required file ops. */
static struct file_operations fops =
    {
        .owner = THIS_MODULE,
        .unlocked_ioctl = memalloc_ioctl,
};

/* Initialize the module for IOCTL commands */
bool memalloc_ioctl_init(void)
{
    major_number = register_chrdev(0, DEVICE_NAME, &fops);
    if (major_number < 0)
    {
        printk("Failed to register a major number\n");
        return false;
    }

    memalloc_class = class_create(CLASS_NAME);
    if (IS_ERR(memalloc_class))
    {
        unregister_chrdev(major_number, DEVICE_NAME);
        printk("Failed to create device class\n");
        return false;
    }

    memalloc_device = device_create(memalloc_class, NULL, MKDEV(major_number, 0), NULL, DEVICE_NAME);
    if (IS_ERR(memalloc_device))
    {
        class_destroy(memalloc_class);
        unregister_chrdev(major_number, DEVICE_NAME);
        printk("Failed to create device\n");
        return false;
    }

    printk("[memalloc] /dev/memalloc created successfully\n");
    return true;
}

void memalloc_ioctl_teardown(void)
{
    /* Destroy the classes too (IOCTL-specific). */
    device_destroy(memalloc_class, MKDEV(major_number, 0));
    class_unregister(memalloc_class);
    class_destroy(memalloc_class);
    unregister_chrdev(major_number, DEVICE_NAME);
    printk("[memalloc] /dev/memalloc removed\n");
}

bool is_address_mapped(unsigned long addr)
{
    struct mm_struct *mm = current->mm;
    pgd_t *pgd = pgd_offset(mm, addr);
    if (pgd_none(*pgd))
        return false;

    p4d_t *p4d = p4d_offset(pgd, addr);
    if (p4d_none(*p4d))
        return false;

    pud_t *pud = pud_offset(p4d, addr);
    if (pud_none(*pud))
        return false;

    pmd_t *pmd = pmd_offset(pud, addr);
    if (pmd_none(*pmd))
        return false;

    pte_t *pte = pte_offset_kernel(pmd, addr);
    if (!pte || pte_none(*pte))
        return false;

    return true;
}

module_init(memalloc_module_init);
module_exit(memalloc_module_exit);