#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "sched.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

extern uint ticks; // trap.c

// Tick actual del reloj. Lectura atómica sin tickslock: clockintr()
// toma tickslock y luego p->lock (en wakeup), así que tomar tickslock
// aquí, con p->lock o mlfq.lock tomados, invertiría el orden de locks.
static uint
now(void)
{
  return __atomic_load_n(&ticks, __ATOMIC_RELAXED);
}

#ifdef SCHED_MLFQ
static const int quantum[MLFQ_NQUEUE] = { MLFQ_Q0, MLFQ_Q1, MLFQ_Q2 };

// Cola doble circular de procesos listos.
struct queue {
  struct proc *item[NPROC];
  int head; // índice del primero
  int n;    // cantidad de elementos
};

// Las tres colas MLFQ. Invariante: un proceso está en exactamente una
// cola si y solo si su estado es RUNNABLE; los procesos RUNNING o
// SLEEPING no están en ninguna cola.
//
// mlfq.lock protege las colas y los campos level/used/turn de los
// procesos que están en ellas. Los de un proceso RUNNING solo los
// modifica ese mismo proceso, en sched_clock(), también con mlfq.lock.
//
// Orden de locks: p->lock antes que mlfq.lock. Nunca se toma p->lock
// con mlfq.lock tomado.
static struct {
  struct spinlock lock;
  struct queue q[MLFQ_NQUEUE];
} mlfq;

static void
q_push_back(struct queue *q, struct proc *p)
{
  if (q->n == NPROC)
    panic("mlfq: cola llena");
  q->item[(q->head + q->n) % NPROC] = p;
  q->n++;
}

static void
q_push_front(struct queue *q, struct proc *p)
{
  if (q->n == NPROC)
    panic("mlfq: cola llena");
  q->head = (q->head + NPROC - 1) % NPROC;
  q->item[q->head] = p;
  q->n++;
}

static struct proc *
q_pop_front(struct queue *q)
{
  struct proc *p;

  if (q->n == 0)
    return 0;
  p = q->item[q->head];
  q->head = (q->head + 1) % NPROC;
  q->n--;
  return p;
}
#endif

static char *
qname(int level)
{
#ifdef SCHED_MLFQ
  static char *names[MLFQ_NQUEUE] = { "Q0", "Q1", "Q2" };
  if (level >= 0 && level < MLFQ_NQUEUE)
    return names[level];
  return "?";
#else
  (void)level;
  return "NA"; // RR no tiene colas de prioridad
#endif
}

// Imprime un evento de planificación. Los argumentos con valor -1 se
// omiten. pid == -1 indica un evento global.
static void
trace(int pid, char *event, int q, int from, int to, int used, int turn,
      char *reason)
{
  if (pid >= 0)
    printk("tick=%d policy=%s pid=%d event=%s", now(), SCHED_NAME, pid, event);
  else
    printk("tick=%d policy=%s pid=- event=%s", now(), SCHED_NAME, event);
  if (q >= 0)
    printk(" q=%s", qname(q));
  if (from >= 0)
    printk(" from=%s to=%s", qname(from), qname(to));
#ifdef SCHED_MLFQ
  if (used >= 0)
    printk(" used=%d", used);
#else
  if (used >= 0)
    printk(" used=NA");
#endif
  if (turn >= 0)
    printk(" turn=%d", turn);
  printk(" reason=%s\n", reason);
}

// Con TRACE=0 la condición es constante y el compilador elimina la llamada.
#define TRACE(...)              \
  do {                          \
    if (SCHED_TRACE)            \
      trace(__VA_ARGS__);       \
  } while (0)

// Marca p como RUNNABLE y, con MLFQ, lo inserta en la cola de su nivel:
// al final, o al frente si front != 0 (proceso desplazado por prioridad).
// Es el único lugar donde un proceso pasa a RUNNABLE.
// Requiere p->lock.
static void
make_runnable(struct proc *p, int front)
{
  if (!holding(&p->lock))
    panic("make_runnable");
  p->state = RUNNABLE;
#ifdef SCHED_MLFQ
  acquire(&mlfq.lock);
  if (front)
    q_push_front(&mlfq.q[p->level], p);
  else
    q_push_back(&mlfq.q[p->level], p);
  release(&mlfq.lock);
#else
  (void)front;
#endif
}

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
#ifdef SCHED_MLFQ
  initlock(&mlfq.lock, "mlfq");
#endif
  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
  }
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  p->pid = allocpid();
  p->state = USED;

  // Todo proceso nuevo empieza en Q0 con consumo cero; no hereda nada.
  p->level = 0;
  p->used = 0;
  p->turn = 0;
  p->ctime = 0;
  p->etime = 0;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  initproc = p;

  p->cwd = namei("/");

  p->ctime = now();
  TRACE(p->pid, "CREATE", 0, -1, -1, 0, -1, "INIT");
  make_runnable(p, 0);

  release(&p->lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid;
  struct proc *np;
  struct proc *p = myproc();

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
    freeproc(np);
    release(&np->lock);
    return -1;
  }
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&np->lock);
  // t_creacion: el hijo ya está completo y aún no se ha ejecutado.
  np->ctime = now();
  TRACE(np->pid, "CREATE", 0, -1, -1, 0, -1, "FORK");
  make_runnable(np, 0); // al final de Q0 (level = used = 0 desde allocproc)
  release(&np->lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // t_terminacion: al entrar en la ruta de salida, antes del resumen
  // y de pasar a ZOMBIE. Se registra también con TRACE=0.
  p->etime = now();
  TRACE(p->pid, "EXIT", p->level, -1, -1, p->used, p->turn, "EXIT");
  printk("[medicion] policy=%s pid=%d name=%s t_creacion=%d "
         "t_terminacion=%d tiempo_sistema=%d\n",
         SCHED_NAME, p->pid, p->name, p->ctime, p->etime,
         p->etime - p->ctime);

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->state = ZOMBIE;

  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  struct proc *pp;
  int havekids, pid;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Found one.
          pid = pp->pid;
          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&pp->xstate,
                      sizeof(pp->xstate)) < 0) {
            release(&pp->lock);
            release(&wait_lock);
            return -1;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
#ifdef SCHED_MLFQ
// MLFQ: toma el primer proceso de la cola no vacía de mayor prioridad.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // Igual que en el original: habilitar interrupciones un instante
    // para no quedar bloqueados si todos los procesos esperan.
    intr_on();
    intr_off();

    p = 0;
    acquire(&mlfq.lock);
    for (int i = 0; i < MLFQ_NQUEUE && p == 0; i++)
      p = q_pop_front(&mlfq.q[i]);
    release(&mlfq.lock);

    if (p == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
      continue;
    }

    // p ya salió de la cola y sigue RUNNABLE: nadie más puede elegirlo
    // ni volver a encolarlo, porque eso solo ocurre al pasar a RUNNABLE.
    acquire(&p->lock);
    if (p->state != RUNNABLE)
      panic("mlfq: proceso no ejecutable en una cola");
    p->state = RUNNING;
    p->turn = 0;
    TRACE(p->pid, "DISPATCH", p->level, -1, -1, p->used, -1, "SELECT");
    c->proc = p;
    swtch(&c->context, &p->context);

    // Don't re-enable interrupts on release.
    mycpu()->intena = 0;

    // Process is done running for now.
    // It should have changed its p->state before coming back.
    c->proc = 0;
    release(&p->lock);
  }
}
#else
// RR: política original de xv6 (recorrido circular de la tabla).
// Solo se añadió la traza de despacho y el contador del turno.
void
scheduler(void)
{
  struct proc *p;
  struct cpu *c = mycpu();

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    int found = 0;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        // Switch to chosen process.  It is the process's job
        // to release its lock and then reacquire it
        // before jumping back to us.
        p->state = RUNNING;
        p->turn = 0;
        TRACE(p->pid, "DISPATCH", 0, -1, -1, 0, -1, "SELECT");
        c->proc = p;
        swtch(&c->context, &p->context);

        // Don't re-enable interrupts on release.
        mycpu()->intena = 0;

        // Process is done running for now.
        // It should have changed its p->state before coming back.
        c->proc = 0;
        found = 1;
      }
      release(&p->lock);
    }
    if (found == 0) {
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
    }
  }
}
#endif

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Ceder la CPU voluntariamente: conserva nivel y consumo y vuelve
// al final de su cola.
void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  TRACE(p->pid, "LEAVE", p->level, -1, -1, p->used, p->turn, "YIELD");
  make_runnable(p, 0);
  sched();
  release(&p->lock);
}

// Dejar la CPU tras una interrupción de reloj, según el motivo que
// devolvió sched_clock(). Un proceso desplazado por prioridad vuelve al
// frente de su cola; en los demás casos, al final.
void
sched_leave(int reason)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  make_runnable(p, reason == LEAVE_PREEMPT);
  sched();
  release(&p->lock);
}

#ifdef SCHED_MLFQ
// Recuperación global de prioridad. Requiere mlfq.lock.
// Nueva Q0 = antigua Q0 + antigua Q1 + antigua Q2 (orden relativo
// conservado); todos con consumo cero. El proceso en ejecución también
// pasa a Q0 con consumo cero; sched_leave() lo pone al final de Q0.
// Los procesos bloqueados no están en ninguna cola y no se tocan.
static void
boost(struct proc *running)
{
  struct queue *q0 = &mlfq.q[0];
  struct proc *pp;

  TRACE(-1, "BOOST", -1, -1, -1, -1, -1, "PERIODIC");
  for (int i = 0; i < q0->n; i++) {
    pp = q0->item[(q0->head + i) % NPROC];
    TRACE(pp->pid, "PRIO_BOOST", -1, 0, 0, pp->used, -1, "BOOST");
    pp->used = 0;
  }
  for (int lvl = 1; lvl < MLFQ_NQUEUE; lvl++) {
    while ((pp = q_pop_front(&mlfq.q[lvl])) != 0) {
      TRACE(pp->pid, "PRIO_BOOST", -1, lvl, 0, pp->used, -1, "BOOST");
      pp->level = 0;
      pp->used = 0;
      q_push_back(q0, pp);
    }
  }
  if (running) {
    TRACE(running->pid, "LEAVE", running->level, -1, -1, running->used,
          running->turn, "BOOST");
    TRACE(running->pid, "PRIO_BOOST", -1, running->level, 0, running->used,
          -1, "BOOST");
    running->level = 0;
    running->used = 0;
  }
}
#endif

// Se llama en cada interrupción de reloj (usertrap/kerneltrap), después
// de clockintr(). p es el proceso en ejecución en esta CPU, o 0.
// Devuelve el motivo por el que p debe dejar la CPU, o LEAVE_NONE.
int
sched_clock(struct proc *p)
{
#ifdef SCHED_MLFQ
  int reason = LEAVE_NONE;
  uint t = now();

  acquire(&mlfq.lock);

  // 1. Contabilizar el tick al proceso en ejecución. Solo se cuenta
  //    tiempo de CPU: los procesos listos o bloqueados no consumen.
  if (p) {
    p->used++;
    p->turn++;
  }

  if (cpuid() == 0 && t % MLFQ_BOOST == 0) {
    // 2. Recuperación global (la CPU 0 es la que cuenta los ticks).
    //    Si coincide con el fin del quantum, no hay además descenso.
    boost(p);
    if (p)
      reason = LEAVE_BOOST;
  } else if (p && p->used >= quantum[p->level]) {
    // 3. Agotó el presupuesto del nivel: baja una cola (o rota en Q2)
    //    y su contador vuelve a cero.
    int from = p->level;
    int to = (from < MLFQ_NQUEUE - 1) ? from + 1 : from;
    TRACE(p->pid, "LEAVE", from, -1, -1, p->used, p->turn, "QUANTUM");
    TRACE(p->pid, to == from ? "ROTATE" : "DEMOTE", -1, from, to, p->used, -1,
          "QUANTUM");
    p->level = to;
    p->used = 0;
    reason = LEAVE_QUANTUM;
  } else if (p) {
    // 4. Desalojo: hay un proceso listo en una cola de mayor prioridad.
    //    Conserva nivel y consumo; volverá al frente de su cola.
    for (int i = 0; i < p->level; i++) {
      if (mlfq.q[i].n > 0) {
        reason = LEAVE_PREEMPT;
        break;
      }
    }
    if (reason == LEAVE_PREEMPT)
      TRACE(p->pid, "LEAVE", p->level, -1, -1, p->used, p->turn, "PREEMPT");
  }

  release(&mlfq.lock);
  return reason;
#else
  // RR original: el proceso cede la CPU en cada tick.
  if (p == 0)
    return LEAVE_NONE;
  p->turn++;
  TRACE(p->pid, "LEAVE", 0, -1, -1, 0, p->turn, "TIMER");
  return LEAVE_TIMER;
#endif
}

// Mensaje de arranque con el planificador seleccionado.
void
sched_banner(void)
{
#ifdef SCHED_MLFQ
  printk("planificador: MLFQ (Q0=%d, Q1=%d, Q2=%d ticks; boost cada %d ticks)\n",
         MLFQ_Q0, MLFQ_Q1, MLFQ_Q2, MLFQ_BOOST);
#else
  printk("planificador: RR (politica original de xv6)\n");
#endif
  printk("trazas: %s\n", SCHED_TRACE ? "activadas (TRACE=1)" : "desactivadas (TRACE=0)");
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    // Bloqueo: sale de la CPU sin entrar a ninguna cola; conserva
    // nivel y consumo.
    TRACE(p->pid, "LEAVE", p->level, -1, -1, p->used, p->turn, "BLOCK");
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        // Despertar: al final de su misma cola, con el consumo que tenía.
        TRACE(p->pid, "WAKEUP", p->level, -1, -1, p->used, -1, "WAKEUP");
        make_runnable(p, 0);
      }
    }
    release(&p->lock);
  }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        TRACE(p->pid, "WAKEUP", p->level, -1, -1, p->used, -1, "KILL");
        make_runnable(p, 0);
      }
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
