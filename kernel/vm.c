#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t) kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext-KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP-(uint64)etext, PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);
  
  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if(*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  if(va >= MAXVA)
    return 0;

  pte = walk(pagetable, va, 0);
  if(pte == 0)
    return 0;
  if((*pte & PTE_V) == 0)
    return 0;
  if((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if(size == 0)
    panic("mappages: size");
  
  a = va;
  last = va + size - PGSIZE;
  for(;;){
    if((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if(*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if(a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t) kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  // for(a = va; a < va + npages*PGSIZE; a += PGSIZE){
  //   if((pte = walk(pagetable, a, 0)) == 0) // leaf page table entry allocated?
  //     continue;   
  //   if((*pte & PTE_V) == 0)  // has physical page been allocated?
  //     continue;
  //   if(do_free){
  //     uint64 pa = PTE2PA(*pte);
  //     kfree((void*)pa);
  //   }
  //   *pte = 0;
  // }

  //------------------------
  for(a = va; a < va + npages * PGSIZE; a += PGSIZE){
    if((pte = walk(pagetable, a, 0)) == 0)
      // panic("uvmunmap: walk");
      continue;
    if((*pte & PTE_V) == 0)
      continue;                               // C2：lazy 空洞，跳过
    if(PTE_FLAGS(*pte) == PTE_V)
      panic("uvmunmap: not a leaf");

    if(do_free)
      kfree((void*)PTE2PA(*pte));             // C3：计数减一，而非直接回收
    *pte = 0;
  }
  //-----------------------------------
}

// Allocate PTEs and physical memory to grow a process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;

  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for(a = oldsz; a < newsz; a += PGSIZE){
    mem = kalloc();
    if(mem == 0){
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if(mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R|PTE_U|xperm) != 0){
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if(newsz >= oldsz)
    return oldsz;

  if(PGROUNDUP(newsz) < PGROUNDUP(oldsz)){
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (pte & (PTE_R|PTE_W|PTE_X)) == 0){
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz)/PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
// int
// uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
// {
//   pte_t *pte;
//   uint64 pa, i;
//   uint flags;
//   char *mem;

//   for(i = 0; i < sz; i += PGSIZE){
//     if((pte = walk(old, i, 0)) == 0)
//       continue;   // page table entry hasn't been allocated
//     if((*pte & PTE_V) == 0)
//       continue;   // physical page hasn't been allocated
//     pa = PTE2PA(*pte);
//     flags = PTE_FLAGS(*pte);
//     if((mem = kalloc()) == 0)
//       goto err;
//     memmove(mem, (char*)pa, PGSIZE);
//     if(mappages(new, i, PGSIZE, (uint64)mem, flags) != 0){
//       kfree(mem);
//       goto err;
//     }
//   }
//   return 0;

//  err:
//   uvmunmap(new, 0, i / PGSIZE, 1);
//   return -1;
// }
// kernel/vm.c —— 改造后的 uvmcopy()
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;

  for(i = 0; i < sz; i += PGSIZE){
    if((pte = walk(old, i, 0)) == 0)
      continue;                     // C2：lazy 页可能尚未映射
    if((*pte & PTE_V) == 0)
      continue;

    pa    = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if(flags & PTE_W)
      flags = (flags & ~PTE_W) | PTE_COW;   // 只有原本可写的页才是 COW 页

    if(mappages(new, i, PGSIZE, pa, flags) != 0)
      goto err;

    if(flags & PTE_COW)
      *pte = PA2PTE(pa) | flags;            // 父进程同样改为只读共享
    pgrefinc(pa);                           // 共享者 +1
      // pa    = PTE2PA(*pte);
    // flags = (PTE_FLAGS(*pte) & ~PTE_W) | PTE_COW;
    // // //----------------------------
    // // flags = PTE_FLAGS(*pte);
    // // if(flags & PTE_W)
    // //   flags = (flags & ~PTE_W) | PTE_COW;   // 只有原本可写的页才是 COW 页
    // // //--------------------------

    // if(mappages(new, i, PGSIZE, pa, flags) != 0)
    //   goto err;

    // // if(mappages(new, i, PGSIZE, pa, flags) != 0)
    // //   goto err;                     // 子进程映射失败：回滚

    // // *pte = PA2PTE(pa) | flags;      // 父进程同样改为只读共享
    // //-----------------------------------------
    // // if(flags & PTE_COW)
    //   *pte = PA2PTE(pa) | flags;            // 父进程同样改为只读共享
    // pgrefinc(pa);                   // 共享者 +1
  }

  sfence_vma();                     // 父页表权限刚被修改，刷新 TLB
  return 0;

 err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}



// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
// int
// copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
// {
//   uint64 n, va0, pa0;
//   pte_t *pte;

//   while(len > 0){
//     va0 = PGROUNDDOWN(dstva);
//     if(va0 >= MAXVA)
//       return -1;
  
//     pa0 = walkaddr(pagetable, va0);
//     if(pa0 == 0) {
//       if((pa0 = vmfault(pagetable, va0, 0)) == 0) {
//         return -1;
//       }
//     }

//     pte = walk(pagetable, va0, 0);
//     // forbid copyout over read-only user text pages.
//     if((*pte & PTE_W) == 0)
//       return -1;
      
//     n = PGSIZE - (dstva - va0);
//     if(n > len)
//       n = len;
//     memmove((void *)(pa0 + (dstva - va0)), src, n);

//     len -= n;
//     src += n;
//     dstva = va0 + PGSIZE;
//   }
//   return 0;
// }

//--------------------------
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if(va0 >= MAXVA)
      return -1;
    pte = walk(pagetable, va0, 0);
    

  //   if(pte == 0 || (*pte & PTE_V) == 0 ){
  //     // C2：尚未映射的 lazy 页，先分配再写
  //     if(vmfault(pagetable, va0, 0) != 0)
  //       return -1;
  //     pte = walk(pagetable, va0, 0);
  //   }
  //   if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
  //       return -1;
  //   if(*pte & PTE_COW){                 // 关键：内核写共享页前先复制
  //     if(cowfault(pagetable, va0) != 0)
  //       return -1;
  //    pte = walk(pagetable, va0, 0);
  //    if(pte == 0 || (*pte & PTE_V) == 0 )
  //     return -1;
  //   }

  //   // 只读用户页（USYSCALL、text 等）不能作为 copyout 的目标
  //   if((*pte & PTE_W) == 0)
  //     return -1;

  //   pa0 = PTE2PA(*pte);
  //   n = PGSIZE - (dstva - va0);
  //   if(n > len)
  //     n = len;
  //   memmove((void *)(pa0 + (dstva - va0)), src, n);
  //   len -= n;  src += n;  dstva = va0 + PGSIZE;
  // }
  // return 0;


    if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0){
      // C2：尚未映射的 lazy 页，先分配再写
      if(vmfault(pagetable, va0, 0) != 0)
        return -1;
      pte = walk(pagetable, va0, 0);
      if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
        return -1;
    }
    if(*pte & PTE_COW){                 // 关键：内核写共享页前先复制
      if(cowfault(pagetable, va0) != 0)
      return -1;
    }

    // 只读用户页（USYSCALL、text 等）不能作为 copyout 的目标
    if((*pte & PTE_W) == 0)
      return -1;

    pa0 = PTE2PA(*pte);
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);
    len -= n;  src += n;  dstva = va0 + PGSIZE;
  }
  return 0;
}
//------------------------------------------
// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    if(va0 >= USYSCALL)      // USYSCALL 在 sz 之外，不作为系统调用缓冲区
      return -1;
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      // C2：lazy 页先分配；C3：COW 页本来可读，walkaddr 能直接拿到 PA
      if(vmfault(pagetable, va0, 1) != 0)
        return -1;
      pa0 = walkaddr(pagetable, va0);
      if(pa0 == 0)
        return -1;
    }
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    va0 = PGROUNDDOWN(srcva);
    if(va0 >= USYSCALL)
      return -1;
     pa0 = walkaddr(pagetable, va0);
     if(pa0 == 0){
       // C2：lazy 页（例如 exec 的参数字符串落在惰性页里）先分配
       if(vmfault(pagetable, va0, 1) != 0)
         return -1;
       pa0 = walkaddr(pagetable, va0);
       if(pa0 == 0)
         return -1;
     }
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *) (pa0 + (srcva - va0));
    while(n > 0){
      if(*p == '\0'){
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if(got_null){
    return 0;
  } else {
    return -1;
  }
}

// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
// uint64
// vmfault(pagetable_t pagetable, uint64 va, int read)
// {
//   return 0;
// }
// 当用户程序访问一个尚未建立映射的虚拟地址时，
// vmfault()完成缺页处理
// 
uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  pte_t *pte;
  char *mem;

  if(va >= MAXVA)
    return -1;

  va  = PGROUNDDOWN(va);
  pte = walk(pagetable, va, 0);

  // 已映射：只可能是“写一页 COW 页”
  if(pte != 0 && (*pte & PTE_V)){
    if(!read && (*pte & PTE_COW))
      return cowfault(pagetable, va);
    return -1;
  }

  // 未映射：C2 的 lazy allocation
  if(va >= myproc()->sz)
    return -1;

  mem = kalloc();                 // ← mem 在这里用上
  if(mem == 0)
    return -1;
  memset(mem, 0, PGSIZE);
  if(mappages(pagetable, va, PGSIZE, (uint64)mem,
              PTE_W | PTE_R | PTE_U | PTE_X) != 0){
    kfree(mem);
    return -1;
  }
  return 0;
}

int
ismapped(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V){
    return 1;
  }
  return 0;
}

// TODO: Print the page table.
static void
vmprint_walk(pagetable_t pagetable, int level)
{
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    
    // 跳过无效的 PTE
    if((pte & PTE_V) == 0)
      continue;
      
    // 如果 PTE 有效，根据当前的 level 打印缩进和内容
    if(level == 2){
      printf("..%d: Pte 0x%lx PA 0x%lx\n", i, pte, PTE2PA(pte));
    } else if(level == 1){
      printf(".. ..%d: Pte 0x%lx PA 0x%lx\n", i, pte, PTE2PA(pte));
    } else if(level == 0){
      printf(".. .. ..%d: Pte 0x%lx PA 0x%lx\n", i, pte, PTE2PA(pte));
    }

    // 只要不是最底层（Level 0），就说明这个 PTE 指向下一级页表，需要递归
    if(level > 0){
      // 注意：这里调用的是 vmprint_walk，千万不要写成之前报错的 vmprint_recursive 了
      vmprint_walk((pagetable_t)PTE2PA(pte), level - 1);
    }
  }
}

void
vmprint(pagetable_t pagetable)
{
  // 删掉原代码里的 TODO 字样
  // 使用 %016lx 确保补齐 16 位（匹配示例中的 0x00000000...）
  printf("Printing the Page table 0x%016lx\n", (uint64)pagetable);
  
  // 【核心修改】Sv39 页表最高级是 Level 2，所以初始必须传 2
  vmprint_walk(pagetable, 2); 
}

// kernel/vm.c 末尾添加
uint64
vmllookup(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  // 1. 检查虚拟地址是否越界
  if(va >= MAXVA)
    return 0;

  // 2. 遍历页表寻找 PTE (Page Table Entry)
  pte = walk(pagetable, va, 0);
  
  // 3. 如果 PTE 不存在，或者 Valid 位为 0，说明未映射
  if(pte == 0)
    return 0;
  if((*pte & PTE_V) == 0)
    return 0;
  
  // 4. 获取物理页基址 (PTE2PA 将 PTE 转换为物理地址)
  pa = PTE2PA(*pte);
  
  // 5. 物理地址 = 物理页基址 + 页内偏移量
  return pa + (va & (PGSIZE - 1));
}

//------------------------------
uint64
cowfault(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  uint64 pa, flags;
  char *mem;

  if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_COW) == 0)
    return -1;

  pa    = PTE2PA(*pte);
  flags = (PTE_FLAGS(*pte) & ~PTE_COW) | PTE_W;

  if((mem = kalloc()) == 0)
    return -1;                          // 内存不足：交给上层杀进程

  memmove(mem, (char*)pa, PGSIZE);      // 复制旧页
  *pte = PA2PTE((uint64)mem) | flags;   // 直接改写 PTE，不能调用 mappages
  kfree((void*)pa);                     // 旧页引用计数减一
  sfence_vma();
    return 0;
}