// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
  // One count per RAM page; both counts and freelist use kmem.lock.
  int refcount[(PHYSTOP - KERNBASE) / PGSIZE];
} kmem;

#define PA_INDEX(pa) (((uint64)(pa) - KERNBASE) / PGSIZE)

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE) {
    // Boot owns each page initially; kfree drops that reference.
    kmem.refcount[PA_INDEX(p)] = 1;
    kfree(p);
  }
}

// Drop a reference to the page of physical memory pointed at by pa.
// Free it only when the last reference disappears. Normally the page
// came from kalloc(); the exception is allocator initialization above.
void
kfree(void *pa)
{
  struct run *r;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  acquire(&kmem.lock);
  if (kmem.refcount[PA_INDEX(pa)] < 1)
    panic("kfree: reference count");
  if (--kmem.refcount[PA_INDEX(pa)] > 0) {
    release(&kmem.lock);
    return;
  }

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;

  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// The caller must already own a reference to this allocated page.
void
kaddref(void *pa)
{
  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kaddref");

  acquire(&kmem.lock);
  if (kmem.refcount[PA_INDEX(pa)] < 1)
    panic("kaddref: reference count");
  kmem.refcount[PA_INDEX(pa)]++;
  release(&kmem.lock);
}

// The caller's reference keeps the page alive while its count is read.
int
krefcount(void *pa)
{
  int count;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("krefcount");

  acquire(&kmem.lock);
  count = kmem.refcount[PA_INDEX(pa)];
  release(&kmem.lock);
  return count;
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r) {
    kmem.freelist = r->next;
    kmem.refcount[PA_INDEX(r)] = 1;
  }
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}
