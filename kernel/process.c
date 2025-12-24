/*
 * Utility functions for process management.
 */

#include "riscv.h"
#include "strap.h"
#include "config.h"
#include "process.h"
#include "elf.h"
#include "string.h"
#include "vmm.h"
#include "pmm.h"
#include "memlayout.h"
#include "sched.h"
#include "spike_interface/spike_utils.h"

// Two functions defined in kernel/usertrap.S
extern char smode_trap_vector[];
extern void return_to_user(trapframe *, uint64 satp);

// trap_sec_start points to the beginning of S-mode trap segment
extern char trap_sec_start[];

// process pool
process procs[NPROC];

// current points to the currently running user-mode application.
process *current = NULL;

// points to the first free page in our simple heap.
uint64 g_ufree_page = USER_FREE_ADDRESS_START;

//
// switch to a user-mode process
//
void switch_to(process *proc)
{
  assert(proc);
  current = proc;

  write_csr(stvec, (uint64)smode_trap_vector);

  proc->trapframe->kernel_sp = proc->kstack;     // process's kernel stack
  proc->trapframe->kernel_satp = read_csr(satp); // kernel page table
  proc->trapframe->kernel_trap = (uint64)smode_trap_handler;

  unsigned long x = read_csr(sstatus);
  x &= ~SSTATUS_SPP; // clear SPP to 0 for user mode
  x |= SSTATUS_SPIE; // enable interrupts in user mode

  write_csr(sstatus, x);
  write_csr(sepc, proc->trapframe->epc);

  uint64 user_satp = MAKE_SATP(proc->pagetable);

  return_to_user(proc->trapframe, user_satp);
}

//
// initialize process pool
//
void init_proc_pool()
{
  memset(procs, 0, sizeof(process) * NPROC);

  for (int i = 0; i < NPROC; ++i)
  {
    procs[i].status = FREE;
    procs[i].pid = i;
  }
}

//
// allocate an empty process
//
process *alloc_process()
{
  int i;
  for (i = 0; i < NPROC; i++)
    if (procs[i].status == FREE)
      break;

  if (i >= NPROC)
  {
    panic("cannot find any free process structure.\n");
    return 0;
  }

  procs[i].trapframe = (trapframe *)alloc_page();
  memset(procs[i].trapframe, 0, sizeof(trapframe));

  procs[i].pagetable = (pagetable_t)alloc_page();
  memset((void *)procs[i].pagetable, 0, PGSIZE);

  procs[i].kstack = (uint64)alloc_page() + PGSIZE;
  uint64 user_stack = (uint64)alloc_page();
  procs[i].trapframe->regs.sp = USER_STACK_TOP;

  procs[i].mapped_info = (mapped_region *)alloc_page();
  memset(procs[i].mapped_info, 0, PGSIZE);

  user_vm_map((pagetable_t)procs[i].pagetable, USER_STACK_TOP - PGSIZE, PGSIZE,
              user_stack, prot_to_type(PROT_WRITE | PROT_READ, 1));
  procs[i].mapped_info[0].va = USER_STACK_TOP - PGSIZE;
  procs[i].mapped_info[0].npages = 1;
  procs[i].mapped_info[0].seg_type = STACK_SEGMENT;

  user_vm_map((pagetable_t)procs[i].pagetable, (uint64)procs[i].trapframe, PGSIZE,
              (uint64)procs[i].trapframe, prot_to_type(PROT_WRITE | PROT_READ, 0));
  procs[i].mapped_info[1].va = (uint64)procs[i].trapframe;
  procs[i].mapped_info[1].npages = 1;
  procs[i].mapped_info[1].seg_type = CONTEXT_SEGMENT;

  user_vm_map((pagetable_t)procs[i].pagetable, (uint64)trap_sec_start, PGSIZE,
              (uint64)trap_sec_start, prot_to_type(PROT_READ | PROT_EXEC, 0));
  procs[i].mapped_info[2].va = (uint64)trap_sec_start;
  procs[i].mapped_info[2].npages = 1;
  procs[i].mapped_info[2].seg_type = SYSTEM_SEGMENT;

  sprint("in alloc_proc. user frame 0x%lx, user stack 0x%lx, user kstack 0x%lx \n",
         procs[i].trapframe, procs[i].trapframe->regs.sp, procs[i].kstack);

  procs[i].total_mapped_region = 3;
  return &procs[i];
}

//
// reclaim a process
//
int free_process(process *proc)
{
  proc->status = ZOMBIE;

  // added @lab3_challenge1: Wake up parent if it is blocked
  if (proc->parent != NULL && proc->parent->status == BLOCKED)
  {
    proc->parent->status = READY;
    insert_to_ready_queue(proc->parent);
  }

  return 0;
}

//
// implements fork syscall
//
int do_fork(process *parent)
{
  sprint("will fork a child from parent %d.\n", parent->pid);
  process *child = alloc_process();

  for (int i = 0; i < parent->total_mapped_region; i++)
  {
    switch (parent->mapped_info[i].seg_type)
    {
    case CONTEXT_SEGMENT:
      *child->trapframe = *parent->trapframe;
      break;
    case STACK_SEGMENT:
      memcpy((void *)lookup_pa(child->pagetable, child->mapped_info[0].va),
             (void *)lookup_pa(parent->pagetable, parent->mapped_info[i].va), PGSIZE);
      break;
    case CODE_SEGMENT:
    {
      // Get physical address for print (lab3_1 / challenge requirement)
      uint64 pa = lookup_pa(parent->pagetable, parent->mapped_info[i].va);
      sprint("do_fork map code segment at pa:%lx of parent to child at va:%lx.\n",
             pa, parent->mapped_info[i].va);

      // Map code segment
      map_pages(
          child->pagetable,
          parent->mapped_info[i].va,
          parent->mapped_info[i].npages * PGSIZE,
          pa,
          prot_to_type(PROT_EXEC | PROT_READ, 1));

      child->mapped_info[child->total_mapped_region].va = parent->mapped_info[i].va;
      child->mapped_info[child->total_mapped_region].npages =
          parent->mapped_info[i].npages;
      child->mapped_info[child->total_mapped_region].seg_type = CODE_SEGMENT;
      child->total_mapped_region++;
      break;
    }

    // Added for lab3_challenge1
    case DATA_SEGMENT:
      // Allocate new physical pages and copy data for the child
      for (int j = 0; j < parent->mapped_info[i].npages; j++)
      {
        void *pa = alloc_page();
        uint64 va = parent->mapped_info[i].va + j * PGSIZE;
        memcpy(pa, (void *)lookup_pa(parent->pagetable, va), PGSIZE);
        user_vm_map((pagetable_t)child->pagetable, va, PGSIZE, (uint64)pa,
                    prot_to_type(PROT_WRITE | PROT_READ, 1));
      }

      child->mapped_info[child->total_mapped_region].va = parent->mapped_info[i].va;
      child->mapped_info[child->total_mapped_region].npages = parent->mapped_info[i].npages;
      child->mapped_info[child->total_mapped_region].seg_type = DATA_SEGMENT;
      child->total_mapped_region++;
      break;
    }
  }

  child->status = READY;
  child->trapframe->regs.a0 = 0;
  child->parent = parent;
  insert_to_ready_queue(child);

  return child->pid;
}

//
// wait for a child process. added @lab3_challenge1
//
int do_wait(int64 pid)
{
  while (1)
  {
    int has_child = 0;
    int found_match = 0;

    // 1. Scan for children
    for (int i = 0; i < NPROC; i++)
    {
      process *p = &procs[i];
      if (p->status != FREE && p->parent == current)
      {
        has_child = 1;

        // pid == -1: wait for any child; pid > 0: wait for specific child
        if (pid == -1 || p->pid == pid)
        {
          found_match = 1;

          // If child is zombie, reclaim it and return
          if (p->status == ZOMBIE)
          {
            int child_pid = p->pid;
            p->status = FREE; // Reclaim
            return child_pid;
          }
        }
      }
    }

    // Error checks
    if (pid != -1 && !found_match)
      return -1; // Specific PID not found/not child
    if (pid == -1 && !has_child)
      return -1; // No children to wait for

    // 2. BLOCK waiting
    // If we are here, valid children exist but are running.
    // Set status to BLOCKED and yield CPU. We will be awakened by free_process().
    current->status = BLOCKED;
    schedule();

    // When we wake up, loop again to check if the child is ZOMBIE.
  }
}