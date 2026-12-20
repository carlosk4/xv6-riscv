// Configuración del planificador, elegida al compilar.
//   make ... SCHEDULER=RR|MLFQ  ->  -DSCHED_RR | -DSCHED_MLFQ
//   make ... TRACE=0|1          ->  -DSCHED_TRACE=0|1

#if defined(SCHED_RR) && defined(SCHED_MLFQ)
#error "Defina solo uno de SCHED_RR o SCHED_MLFQ"
#endif
#if !defined(SCHED_RR) && !defined(SCHED_MLFQ)
#define SCHED_RR
#endif
#ifndef SCHED_TRACE
#define SCHED_TRACE 0
#endif

#ifdef SCHED_MLFQ
#define SCHED_NAME "MLFQ"
#else
#define SCHED_NAME "RR"
#endif

// Parámetros MLFQ.
#define MLFQ_NQUEUE 3
#define MLFQ_Q0 5            // presupuesto (ticks de CPU) en Q0
#define MLFQ_Q1 10           // en Q1
#define MLFQ_Q2 15           // en Q2
#define MLFQ_BOOST 100       // recuperación global cada 100 ticks de reloj

// Motivos por los que un proceso deja la CPU en una interrupción de reloj.
#define LEAVE_NONE    0      // sigue ejecutándose
#define LEAVE_TIMER   1      // RR: cada tick
#define LEAVE_QUANTUM 2      // MLFQ: agotó su presupuesto (descenso o rotación)
#define LEAVE_PREEMPT 3      // MLFQ: hay un proceso listo de mayor prioridad
#define LEAVE_BOOST   4      // MLFQ: recuperación global de prioridad
