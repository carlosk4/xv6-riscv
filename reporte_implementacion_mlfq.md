# Implementación y evaluación de MLFQ en xv6

## 1. Integrantes y contribuciones

| Integrante | Código | Responsabilidades |
|---|---|---|
| Joan Lorenzo Hinestroza Cantillo | 2516995 | Preparación del entorno (WSL, Ubuntu y dependencias); integración del código en la rama `MLFQ`; compilación con `SCHEDULER` y `TRACE`; ejecución de la prueba y generación de los cuatro logs de `evidencias/`; revisión de la sección 6 (trazas y los cinco puntos observados); entrega del repositorio. |
| Juan Sebastian Duarte Quintero | 2516473 | Revisión y explicación del código del kernel (`kernel/proc.c`, `kernel/trap.c`): colas, `sched_clock`, recuperación de prioridad y sincronización; revisión del análisis de la comparación con RR (sección 7). |

## 2. Entorno y versiones

| Elemento | Valor |
|---|---|
| Repositorio oficial | <https://github.com/mit-pdos/xv6-riscv> |
| Commit base | `fa2ddcb7ca87a77af579380a6eafd5aff163b44f` (*usertests: bound the zero-length pipe read regression test*) |
| Nuestro repositorio | <https://github.com/carlosk4/xv6-riscv>, rama `MLFQ` (creada desde `riscv`) |
| Sistema | Windows + WSL2, Ubuntu 24.04.5 LTS (en la tarea anterior, documentada en `reporte.md`, usábamos 24.04.1; actualizamos el sistema entre ambas tareas) |
| Compilador | `riscv64-linux-gnu-gcc` (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0 |
| QEMU | `qemu-system-riscv64` 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.20) |
| CPU virtuales | 1 (`CPUS=1`) en todas las demostraciones y mediciones |

## 3. Reglas y parámetros

Implementamos la variante de MLFQ que pide el enunciado. La siguiente tabla relaciona cada regla con la parte del código donde la aplicamos.

| Regla del enunciado | Cómo la implementamos |
|---|---|
| 3.1 Tres colas: Q0 = 5, Q1 = 10, Q2 = 15 ticks | Definimos los tres valores en `kernel/sched.h` (`MLFQ_Q0`, `MLFQ_Q1`, `MLFQ_Q2`) y las tres colas en `kernel/proc.c` (`mlfq.q[3]`). |
| 3.1 El consumo solo aumenta mientras el proceso se ejecuta y se conserva entre turnos | En cada tick del reloj, `sched_clock()` suma 1 al contador `used` del proceso que está usando la CPU, y a ningún otro. El contador solo vuelve a 0 cuando el proceso baja de cola, rota en Q2 o recibe la recuperación de prioridad. |
| 3.2.1 Todo proceso nuevo entra al final de Q0 con consumo 0, sin heredar nada del padre | `allocproc()` pone `level = 0` y `used = 0`, y `kfork()` coloca al hijo al final de Q0. `exec` no cambia estos valores. |
| 3.2.2 Siempre se elige la cola no vacía de mayor prioridad | `scheduler()` revisa Q0, luego Q1 y luego Q2, y toma el primer proceso de la primera cola que tenga alguno. |
| 3.2.3 Round Robin dentro de cada cola | Cada cola atiende por orden de llegada: se toma el primero y, al terminar su turno, vuelve al final. |
| 3.3 Descenso Q0 → Q1 → Q2 y rotación en Q2, con el contador en 0 | Cuando `used` alcanza el quantum de su cola, `sched_clock()` baja el proceso una cola (en Q2 se queda en Q2), pone `used` en 0 y lo manda al final de su nueva cola. |
| 3.3 Un tick no implica que se venza el quantum | Con MLFQ, un proceso solo suelta la CPU si agotó su quantum, si aparece uno de mayor prioridad o si llega la recuperación. En los demás ticks sigue ejecutándose. |
| 3.4 Bloquearse y despertar no cambian el nivel ni el consumo | `sleep()` no toca `level` ni `used`, y mientras el proceso está bloqueado no está en ninguna cola. Al despertar, `wakeup()` lo pone al final de su misma cola. `yield()` hace lo mismo sin cambiar nada. |
| 3.5 Recuperación de prioridad cada 100 ticks del reloj | Cuando el reloj llega a un múltiplo de 100, `sched_clock()` llama a `boost()`. La nueva Q0 queda formada por los procesos que estaban en Q0, luego los de Q1, luego los de Q2 y, al final, el que se estaba ejecutando, todos con `used = 0`. Los procesos bloqueados no cambian. |
| 3.5 Fin de quantum y recuperación en el mismo tick | `sched_clock()` cuenta primero el tick. Si toca recuperación, la aplica y no revisa el quantum, así que no hay descenso ese mismo tick. |
| 3.6 Desalojo por un proceso de mayor prioridad, a más tardar en la siguiente interrupción del reloj | En cada tick, `sched_clock()` revisa si hay procesos esperando en una cola de mayor prioridad. Si los hay, el proceso actual suelta la CPU y vuelve **al frente** de su cola, con su nivel y su consumo intactos. Un proceso de igual prioridad no provoca desalojo. |
| 4 Selección del planificador al compilar | Agregamos la variable `SCHEDULER` al `Makefile`. Si no se indica, se usa `RR`, y un valor no válido detiene la compilación con un mensaje. |

## 4. Diseño e implementación

### 4.1 Estructuras de datos

Cada cola es un arreglo circular de procesos al que se puede agregar por el frente o por el final. Lo definimos en `kernel/proc.c` y solo se compila con MLFQ:

```c
struct queue {
  struct proc *item[NPROC]; // cola circular
  int head;
  int n;
};

static struct {
  struct spinlock lock;
  struct queue q[MLFQ_NQUEUE]; // Q0, Q1, Q2
} mlfq;
```

Usamos tres operaciones: `q_push_back()` agrega al final, `q_push_front()` agrega al frente (para el proceso desalojado) y `q_pop_front()` saca el primero. Cada cola tiene espacio para `NPROC` procesos, el máximo que admite xv6, así que nunca se llena.

A `struct proc` (`kernel/proc.h`) le agregamos estos campos:

| Campo | Uso |
|---|---|
| `level` | Cola en la que está el proceso (0, 1 o 2). |
| `used` | Ticks de CPU que lleva consumidos en su cola actual. |
| `turn` | Ticks del turno actual (solo para las trazas). |
| `ctime`, `etime` | `t_creacion` y `t_terminacion`. |

### 4.2 Funciones

| Función (`kernel/proc.c`) | Qué hace |
|---|---|
| `make_runnable(p, front)` | Marca un proceso como listo para ejecutarse y, con MLFQ, lo pone al final o al frente de su cola. Es el único lugar donde ocurre este cambio; la llaman `userinit`, `kfork`, `yield`, `sched_leave`, `wakeup` y `kkill`. |
| `scheduler()` | Elige el siguiente proceso. Tiene dos versiones: la de MLFQ toma el primero de la cola no vacía de mayor prioridad; la de RR es el ciclo original de xv6, al que solo le agregamos la traza. |
| `sched_clock(p)` | Se ejecuta en cada tick del reloj. Cuenta el tick y decide si el proceso debe soltar la CPU: por quantum agotado (con descenso o rotación), por recuperación o por desalojo. En RR siempre indica que debe soltarla, igual que el `yield()` original. |
| `sched_leave(reason)` | Devuelve el proceso a su cola (al frente si fue desalojado) y le pasa la CPU al planificador. |
| `boost(running)` | Aplica la recuperación de prioridad. |
| `yield()` | Cesión voluntaria de la CPU: el proceso vuelve al final de su cola sin cambiar nivel ni consumo. |
| `trace(...)` / macro `TRACE` | Imprime un evento. Con `TRACE=0` la llamada desaparece al compilar. |
| `sched_banner()` | Muestra al arrancar qué planificador se usa y con qué parámetros. |

También modificamos funciones que ya existían:

- `allocproc()`: pone en 0 los campos nuevos.
- `userinit()` y `kfork()`: registran el tick de creación, imprimen `CREATE` y colocan el proceso en su cola.
- `kexit()`: registra el tick de terminación, imprime `EXIT` y el resumen `[medicion]`.
- `sleep()`: imprime `LEAVE ... reason=BLOCK`.
- `wakeup()` y `kkill()`: imprimen `WAKEUP` y devuelven el proceso a su cola.
- `usertrap()` y `kerneltrap()`, en `kernel/trap.c`: reemplazamos el `yield()` que se hacía en cada tick por `sched_clock()` y `sched_leave()`. Si en ese tick no hay ningún proceso ejecutándose, `sched_clock()` solo revisa si toca la recuperación.

### 4.3 Sincronización

En xv6 varias partes del kernel pueden querer modificar los mismos datos casi al mismo tiempo, por ejemplo, el reloj despertando un proceso mientras el planificador elige otro. Para evitar que las colas o los contadores queden inconsistentes, seguimos estas reglas:

- **Un proceso está en una cola si y solo si está listo para ejecutarse.** Los procesos en ejecución o bloqueados no están en ninguna cola. Marcar un proceso como listo y meterlo en su cola ocurre siempre junto, dentro de `make_runnable()`.
- **Las colas tienen su propio cerrojo (`mlfq.lock`).** Este cerrojo protege las colas y los contadores `level`, `used` y `turn` de los procesos que están en ellas. Los contadores de un proceso en ejecución solo los modifica ese mismo proceso, dentro de `sched_clock()`, también con el cerrojo tomado.
- **Siempre tomamos los cerrojos en el mismo orden:** primero el del proceso (`p->lock`) y después el de las colas. Así dos partes del kernel nunca quedan esperándose mutuamente. Por eso el planificador saca el proceso de la cola, suelta el cerrojo de las colas y solo después toma el del proceso; mientras tanto, el proceso ya no está en ninguna cola, así que nadie más puede elegirlo.
- **Leemos el reloj sin tomar su cerrojo** (con una lectura atómica de `ticks`). La rutina del reloj toma su cerrojo y luego el de un proceso; si nosotros hiciéramos lo contrario, se invertiría el orden.
- `sched_leave()` suelta el cerrojo de las colas antes de pasar la CPU al planificador, porque xv6 exige que en ese momento solo esté tomado el del proceso.
- Las trazas se imprimen con `printk`, que usa únicamente su propio cerrojo.

Para comprobar que estos cambios no rompen el resto del sistema, ejecutamos la batería oficial de pruebas de xv6 (`usertests -q`) con el kernel MLFQ, con 1 y con 3 CPU. Pasó completa en ambos casos.

### 4.4 Archivos modificados y nuevos

| Archivo | Tipo | Finalidad |
|---|---|---|
| `Makefile` | Modificado | Variables `SCHEDULER` (`RR`/`MLFQ`, por defecto `RR`) y `TRACE` (`0`/`1`, por defecto `0`), con un mensaje de error si el valor no es válido. Un archivo auxiliar, `.schedconf`, obliga a recompilar el kernel si cambia la configuración. También agregamos `_mlfqtest` a la lista de programas. |
| `kernel/sched.h` | Nuevo | Parámetros de MLFQ, opciones de configuración y motivos por los que un proceso suelta la CPU. Lo creamos como encabezado porque lo usan tanto `proc.c` como `trap.c`. |
| `kernel/proc.h` | Modificado | Campos `level`, `used`, `turn`, `ctime` y `etime`. |
| `kernel/proc.c` | Modificado | Colas, planificadores RR y MLFQ, conteo de ticks, recuperación, desalojo, trazas y medición. |
| `kernel/trap.c` | Modificado | Llamada a `sched_clock()` y `sched_leave()` en cada tick del reloj. |
| `kernel/defs.h` | Modificado | Declaraciones de `sched_clock`, `sched_leave` y `sched_banner`. |
| `kernel/main.c` | Modificado | Mensaje de arranque con el planificador. |
| `user/mlfqtest.c` | Nuevo | Programa de prueba (código de referencia del enunciado). |
| `.gitignore` | Modificado | Ignora `.schedconf`. |
| `evidencias/*.log` | Nuevos | Logs de trazas y de tiempos. |
| `reporte_implementacion_mlfq.md` | Nuevo | Este reporte. |
| `user/rrdemo.c` | Nuevo (tarea anterior) | Programa de la tarea anterior que muestra la alternancia de RR: dos hijos imprimen el tick cada vez que recuperan la CPU. Sigue en la imagen, pero no se usa en esta prueba. |
| `Makefile` (línea `_rrdemo`) | Modificado (tarea anterior) | Agrega `rrdemo` a la lista de programas. |
| `reporte.md` | Nuevo (tarea anterior) | Reporte de la tarea anterior sobre la planificación en xv6. |
| `img/captura_1.png`, `img/captura_2.png`, `img/captura_3.png` | Nuevos (tarea anterior) | Capturas usadas en `reporte.md`. |

Las filas marcadas como *tarea anterior* vienen del commit `b576c3b`, anterior a este proyecto. Las incluimos para que la lista cubra todos los cambios frente al commit base `fa2ddcb`.

## 5. Compilación y ejecución

Dependencias (Ubuntu/WSL):

```bash
sudo apt-get install -y git build-essential gcc-riscv64-linux-gnu qemu-system-misc
git clone https://github.com/carlosk4/xv6-riscv.git && cd xv6-riscv
git checkout MLFQ
```

Selección del planificador:

```bash
make clean
make qemu CPUS=1 SCHEDULER=MLFQ
```

```bash
make clean
make qemu CPUS=1 SCHEDULER=RR     # equivalente a: make qemu CPUS=1
```

Con un valor no válido, la compilación se detiene:

```console
$ make qemu CPUS=1 SCHEDULER=FOO
Makefile:73: *** SCHEDULER='FOO' no reconocido. Valores validos: RR, MLFQ.  Stop.
$ make qemu CPUS=1 TRACE=2
Makefile:81: *** TRACE='2' no reconocido. Valores validos: 0, 1.  Stop.
```

Al arrancar, xv6 muestra el planificador activo:

```text
xv6 kernel is booting
planificador: MLFQ (Q0=5, Q1=10, Q2=15 ticks; boost cada 100 ticks)
trazas: activadas (TRACE=1)
```

```text
xv6 kernel is booting
planificador: RR (politica original de xv6)
trazas: desactivadas (TRACE=0)
```

Para obtener las evidencias ejecutamos estos comandos. En cada uno, dentro de xv6, escribimos `mlfqtest 1000` y, al terminar, salimos de QEMU con `Ctrl-a` y luego `x`:

```bash
make clean && make qemu CPUS=1 SCHEDULER=MLFQ TRACE=1 2>&1 | tee evidencias/evidencia_mlfq.log
make clean && make qemu CPUS=1 SCHEDULER=RR   TRACE=1 2>&1 | tee evidencias/evidencia_rr.log
make clean && make qemu CPUS=1 SCHEDULER=MLFQ TRACE=0 2>&1 | tee evidencias/tiempos_mlfq.log
make clean && make qemu CPUS=1 SCHEDULER=RR   TRACE=0 2>&1 | tee evidencias/tiempos_rr.log
```

Cada línea de traza tiene este formato:

```text
tick=<reloj> policy=<RR|MLFQ> pid=<pid> event=<evento> [q=<cola>] [from=<cola> to=<cola>] [used=<consumo>] [turn=<ticks del turno>] reason=<motivo>
```

| Evento | Significado | Motivos |
|---|---|---|
| `CREATE` | Se creó el proceso y entró a su cola | `INIT`, `FORK` |
| `DISPATCH` | El planificador le da la CPU | `SELECT` |
| `LEAVE` | Suelta la CPU (`used` es el consumo antes de volver a 0) | `QUANTUM`, `PREEMPT`, `BOOST`, `BLOCK`, `YIELD`, `TIMER` (RR) |
| `DEMOTE` | Baja de cola | `QUANTUM` |
| `ROTATE` | Agota su quantum en Q2 y pasa al final de Q2 | `QUANTUM` |
| `BOOST` | Comienza una recuperación de prioridad (`pid=-`) | `PERIODIC` |
| `PRIO_BOOST` | Proceso que sube a Q0 por la recuperación | `BOOST` |
| `WAKEUP` | Despierta y vuelve a su cola | `WAKEUP`, `KILL` |
| `EXIT` | El proceso termina | `EXIT` |

En RR, la cola y el consumo se muestran como `NA` porque no aplican. Además, con cualquier valor de `TRACE`, cada proceso imprime al terminar:

```text
[medicion] policy=<RR|MLFQ> pid=<pid> name=<nombre> t_creacion=<tick> t_terminacion=<tick> tiempo_sistema=<ticks>
```

## 6. Prueba

### 6.1 Objetivo y programa

`user/mlfqtest.c` crea tres procesos hijos que solo hacen cálculos, con cantidades de trabajo en proporción 1:2:4. Para que empiecen en condiciones parecidas, cada hijo espera a leer un byte de una tubería, y el padre escribe los tres bytes de una sola vez. Con esta prueba buscamos observar cómo los hijos se turnan dentro de cada cola, cómo consumen su quantum, cómo bajan de Q0 a Q1 y a Q2, cómo rotan en Q2 y cómo actúa la recuperación de prioridad. También la usamos para comparar los tiempos con RR.

### 6.2 Calibración

| `base` | Trabajo 1 (ticks en el sistema, MLFQ) | Resultado |
|---:|---:|---|
| 100 | 3 | Ningún hijo sale de Q0 y no hay recuperación con hijos activos. |
| 1000 | 95 | Se observan las cinco condiciones de la sección 5.4 del enunciado. |

**Parámetro final: `base = 1000`** (1000, 2000 y 4000 unidades de cálculo).

### 6.3 Comportamiento esperado

Los hijos entran a Q0 con consumo 0 y se turnan por orden de llegada. Cada uno usa 5 ticks en Q0 y baja a Q1, luego 10 ticks en Q1 y baja a Q2. En Q2 rota cada 15 ticks. Cada 100 ticks del reloj, los hijos que esperan turno y el que se está ejecutando vuelven a Q0 con consumo 0. Los tres terminan y el padre recoge sus resultados. En RR no hay descensos ni recuperaciones.

### 6.4 Resultado observado

Log completo: [`evidencias/evidencia_mlfq.log`](evidencias/evidencia_mlfq.log). Ejecutamos `mlfqtest 1000` en el tick 1055. Antes de eso xv6 estaba esperando el comando, y el log solo registra las recuperaciones periódicas, que no afectan a ningún proceso (`event=BOOST`). El padre es el pid 3, y los trabajos 1, 2 y 3 son los pid 4, 5 y 6.

```text
tick=1055 policy=MLFQ pid=4 event=CREATE q=Q0 used=0 reason=FORK
tick=1055 policy=MLFQ pid=5 event=CREATE q=Q0 used=0 reason=FORK
tick=1055 policy=MLFQ pid=6 event=CREATE q=Q0 used=0 reason=FORK
trabajo=1 pid=4 unidades=1000
trabajo=2 pid=5 unidades=2000
trabajo=3 pid=6 unidades=4000
tick=1056 policy=MLFQ pid=3 event=LEAVE q=Q0 used=1 turn=1 reason=BLOCK
```

Los tres hijos entran a Q0 con consumo 0. El padre escribe los 3 bytes antes de que los hijos se ejecuten, así que ninguno tiene que esperar en `read`. El padre queda bloqueado en `wait` con `used=1`.

**1. Turnos entre hijos de igual prioridad**

```text
tick=1056 policy=MLFQ pid=4 event=DISPATCH q=Q0 used=0 reason=SELECT
tick=1061 policy=MLFQ pid=4 event=LEAVE q=Q0 used=5 turn=5 reason=QUANTUM
tick=1061 policy=MLFQ pid=4 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=1061 policy=MLFQ pid=5 event=DISPATCH q=Q0 used=0 reason=SELECT
tick=1066 policy=MLFQ pid=5 event=LEAVE q=Q0 used=5 turn=5 reason=QUANTUM
tick=1066 policy=MLFQ pid=5 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=1066 policy=MLFQ pid=6 event=DISPATCH q=Q0 used=0 reason=SELECT
tick=1071 policy=MLFQ pid=6 event=LEAVE q=Q0 used=5 turn=5 reason=QUANTUM
tick=1071 policy=MLFQ pid=6 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=1071 policy=MLFQ pid=4 event=DISPATCH q=Q1 used=0 reason=SELECT
```

- Esperábamos que en Q0 se ejecutaran por orden de llegada (4, 5, 6) y que cada uno usara su turno completo de 5 ticks.
- Observamos que el 4 se ejecuta entre los ticks 1056 y 1061, el 5 entre 1061 y 1066 y el 6 entre 1066 y 1071, cada uno con `turn=5`. En Q1 se repite el orden: el 4 entre 1071 y 1081, el 5 entre 1081 y 1091 y el 6 desde 1091. En Q2 se turnan el 5 y el 6 (1150–1165, 1165–1180 y 1180–1195).
- Concluimos que se cumple el turno por orden de llegada dentro de cada cola y el quantum de cada nivel.

**2. Descensos de Q0 a Q1 y de Q1 a Q2 de cada hijo**

| Hijo | Q0 → Q1 | Q1 → Q2 |
|---|---|---|
| pid 4 | tick 1061, `used=5` | tick 1081, `used=10` |
| pid 5 | tick 1066, `used=5` | tick 1091, `used=10` |
| pid 6 | tick 1071, `used=5` | tick 1145, `used=10` |

```text
tick=1081 policy=MLFQ pid=4 event=DEMOTE from=Q1 to=Q2 used=10 reason=QUANTUM
tick=1091 policy=MLFQ pid=5 event=DEMOTE from=Q1 to=Q2 used=10 reason=QUANTUM
tick=1145 policy=MLFQ pid=6 event=DEMOTE from=Q1 to=Q2 used=10 reason=QUANTUM
```

- Esperábamos que cada hijo bajara tras acumular 5 ticks en Q0 y 10 en Q1.
- Observamos dos cosas:
  - El pid 6 estaba en Q1 con `used=9` cuando llegó la recuperación del tick 1100, así que volvió a Q0. Después repitió el recorrido: bajó a Q1 en el tick 1115 y a Q2 en el 1145.
  - La siguiente vez que cada hijo recibe la CPU, aparece en la nueva cola con `used=0` (por ejemplo, `tick=1071 pid=4 DISPATCH q=Q1 used=0`), lo que muestra que el contador vuelve a 0.
- Concluimos que la regla se cumple.

**3. Rotación en Q2**

```text
tick=1150 policy=MLFQ pid=5 event=DISPATCH q=Q2 used=0 reason=SELECT
tick=1165 policy=MLFQ pid=5 event=LEAVE q=Q2 used=15 turn=15 reason=QUANTUM
tick=1165 policy=MLFQ pid=5 event=ROTATE from=Q2 to=Q2 used=15 reason=QUANTUM
tick=1165 policy=MLFQ pid=6 event=DISPATCH q=Q2 used=0 reason=SELECT
```

- Esperábamos que, al consumir 15 ticks en Q2, el proceso siguiera en Q2, pasara al final y su contador volviera a 0.
- Observamos que el pid 5 rota en el tick 1165 y le sigue el pid 6. Hay más rotaciones: el pid 6 en el 1180 y el pid 5 en el 1195. Luego el pid 6 rota en los ticks 1240, 1255, 1270 y 1285; como ya está solo en la cola, vuelve a recibir la CPU de inmediato.
- Concluimos que la regla se cumple.

**4. Recuperación de prioridad con hijos activos**

```text
tick=1091 policy=MLFQ pid=6 event=DISPATCH q=Q1 used=0 reason=SELECT
tick=1100 policy=MLFQ pid=- event=BOOST reason=PERIODIC
tick=1100 policy=MLFQ pid=4 event=PRIO_BOOST from=Q2 to=Q0 used=0 reason=BOOST
tick=1100 policy=MLFQ pid=5 event=PRIO_BOOST from=Q2 to=Q0 used=0 reason=BOOST
tick=1100 policy=MLFQ pid=6 event=LEAVE q=Q1 used=9 turn=9 reason=BOOST
tick=1100 policy=MLFQ pid=6 event=PRIO_BOOST from=Q1 to=Q0 used=9 reason=BOOST
tick=1100 policy=MLFQ pid=4 event=DISPATCH q=Q0 used=0 reason=SELECT
tick=1105 policy=MLFQ pid=4 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=1105 policy=MLFQ pid=5 event=DISPATCH q=Q0 used=0 reason=SELECT
tick=1110 policy=MLFQ pid=5 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=1110 policy=MLFQ pid=6 event=DISPATCH q=Q0 used=0 reason=SELECT
```

- Esperábamos que la nueva Q0 se formara con los procesos que esperaban en Q0, Q1 y Q2, en ese orden, y al final el que se estaba ejecutando, todos con consumo 0.
- Observamos lo siguiente en el tick 1100:
  - En Q0 y Q1 no había procesos esperando; en Q2 estaban el 4 y el 5, que pasan a Q0 en ese orden.
  - El pid 6 se estaba ejecutando en Q1 con `used=9`: su turno se interrumpe (`LEAVE ... reason=BOOST`) y queda al final de Q0.
  - La nueva Q0 es [4, 5, 6], y el orden en que reciben la CPU después (el 4 en el tick 1100, el 5 en el 1105 y el 6 en el 1110) lo confirma. Todos empiezan con `used=0`.
- En el tick 1200 se repite con dos hijos activos: el pid 5 pasa de Q2 a Q0 y el pid 6, que se estaba ejecutando con `used=5`, queda detrás.
- **Fin de quantum y recuperación en el mismo tick (tick 1300):**

  ```text
  tick=1285 policy=MLFQ pid=6 event=DISPATCH q=Q2 used=0 reason=SELECT
  tick=1300 policy=MLFQ pid=- event=BOOST reason=PERIODIC
  tick=1300 policy=MLFQ pid=6 event=LEAVE q=Q2 used=15 turn=15 reason=BOOST
  tick=1300 policy=MLFQ pid=6 event=PRIO_BOOST from=Q2 to=Q0 used=15 reason=BOOST
  tick=1300 policy=MLFQ pid=6 event=DISPATCH q=Q0 used=0 reason=SELECT
  ```

  El pid 6 completó sus 15 ticks en Q2 justo en el tick de la recuperación. El kernel contó el tick (`used=15`) y aplicó la recuperación, sin rotación, como pide la sección 3.5 del enunciado.
- Concluimos que la regla se cumple.

**5. Terminación de los tres hijos**

```text
tick=1150 policy=MLFQ pid=4 event=EXIT q=Q2 used=5 turn=5 reason=EXIT
tick=1150 policy=MLFQ pid=3 event=WAKEUP q=Q0 used=1 reason=WAKEUP
tick=1150 policy=MLFQ pid=3 event=DISPATCH q=Q0 used=1 reason=SELECT
tick=1150 policy=MLFQ pid=5 event=DISPATCH q=Q2 used=0 reason=SELECT
tick=1215 policy=MLFQ pid=5 event=EXIT q=Q1 used=5 turn=5 reason=EXIT
tick=1301 policy=MLFQ pid=6 event=EXIT q=Q0 used=1 turn=1 reason=EXIT
tick=1301 policy=MLFQ pid=3 event=EXIT q=Q0 used=1 turn=0 reason=EXIT
```

- Observamos que los hijos terminan en los ticks 1150, 1215 y 1301, y que el padre termina después de recoger a los tres.
- Concluimos que la prueba termina correctamente.

### 6.5 Turnos más cortos que el quantum

| Caso | Evidencia | Motivo y qué pasa con el contador |
|---|---|---|
| pid 6, 9 ticks en Q1 | `tick=1100 LEAVE q=Q1 used=9 turn=9 reason=BOOST` | Recuperación: `used` pasa de 9 a 0 y el proceso queda en Q0, sin descenso. |
| pid 6, 5 ticks en Q2 | `tick=1200 LEAVE q=Q2 used=5 turn=5 reason=BOOST` | Recuperación. |
| pid 4, 5 ticks en Q2 | `tick=1150 EXIT used=5 turn=5` | Terminó su trabajo. |
| pid 5, 5 ticks en Q1 | `tick=1215 EXIT used=5 turn=5` | Terminó su trabajo. |
| pid 6, 1 tick en Q0 | `tick=1301 EXIT used=1 turn=1` | Terminó su trabajo. |
| pid 3 (padre) | `tick=1056 LEAVE used=1 reason=BLOCK` y `tick=1150 WAKEUP q=Q0 used=1` | Se bloquea en `wait` y, tras 94 ticks, despierta en Q0 con el mismo `used=1` (regla 3.4). |

Cuando el padre despierta en el tick 1150, recibe la CPU antes que el pid 5 porque está en Q0 y el pid 5 en Q2. Esto muestra la regla 3.2.2: siempre se atiende primero la cola de mayor prioridad.

### 6.6 Ejecución con RR

Log completo: [`evidencias/evidencia_rr.log`](evidencias/evidencia_rr.log).

```text
tick=316 policy=RR pid=4 event=DISPATCH q=NA used=NA reason=SELECT
tick=317 policy=RR pid=4 event=LEAVE q=NA used=NA turn=1 reason=TIMER
tick=317 policy=RR pid=5 event=DISPATCH q=NA used=NA reason=SELECT
tick=318 policy=RR pid=5 event=LEAVE q=NA used=NA turn=1 reason=TIMER
tick=318 policy=RR pid=6 event=DISPATCH q=NA used=NA reason=SELECT
tick=319 policy=RR pid=6 event=LEAVE q=NA used=NA turn=1 reason=TIMER
tick=319 policy=RR pid=4 event=DISPATCH q=NA used=NA reason=SELECT
```

- Con RR, cada hijo suelta la CPU en cada tick (`turn=1`, `reason=TIMER`) y se turnan 4, 5, 6.
- El log no tiene ningún `DEMOTE`, `ROTATE`, `BOOST` ni `PRIO_BOOST`.
- Los hijos terminan en los ticks 424, 494 y 570.

## 7. Comparación con RR

### 7.1 Puntos de medición

Medimos en los mismos lugares del código con ambos planificadores:

- `t_creacion`: en `kfork()`, cuando el hijo ya está completo y justo antes de ponerlo en su cola, es decir, antes de que se ejecute por primera vez.
- `t_terminacion`: al comienzo de `kexit()`, antes de imprimir el resumen y de que el proceso termine del todo.
- `tiempo_sistema = t_terminacion - t_creacion`. El kernel lo imprime al terminar cada proceso, con trazas o sin ellas.

Esta medida incluye la espera en la tubería, el tiempo esperando turno y el tiempo de ejecución.

### 7.2 Resultados (`TRACE=0`, `base = 1000`, `CPUS=1`)

Logs: [`evidencias/tiempos_rr.log`](evidencias/tiempos_rr.log) y [`evidencias/tiempos_mlfq.log`](evidencias/tiempos_mlfq.log).

| Trabajo | Unidades | PID (RR / MLFQ) | RR: creación → terminación | MLFQ: creación → terminación |
|---|---:|---|---|---|
| 1 | 1000 | 4 / 4 | 72 → 177 | 283 → 405 |
| 2 | 2000 | 5 / 5 | 72 → 249 | 283 → 457 |
| 3 | 4000 | 6 / 6 | 72 → 322 | 283 → 536 |

| Trabajo | Unidades de cálculo | Tiempo en el sistema RR (ticks) | Tiempo en el sistema MLFQ (ticks) | Diferencia MLFQ − RR (ticks) |
|---|---:|---:|---:|---:|
| 1 | 1000 | 105 | 122 | +17 |
| 2 | 2000 | 177 | 174 | −3 |
| 3 | 4000 | 250 | 253 | +3 |

En las ejecuciones con trazas obtuvimos 108 / 178 / 254 ticks con RR y 95 / 160 / 246 con MLFQ.

### 7.3 Análisis

- Los tres hijos solo hacen cálculos y hay una sola CPU, así que el trabajo total es el mismo con ambos planificadores. Por eso el último en terminar lo hace en ambos casos unos 250 ticks después de la creación. La diferencia de 3 ticks en el trabajo 3 está dentro de la variación normal entre ejecuciones (ver 7.4).
- **Con RR**, cada proceso recibe 1 tick por turno. Mientras los tres están activos, cada uno avanza a un tercio de la velocidad, así que el trabajo 1, que necesita unos 35 ticks de CPU, termina hacia los 3 × 35 ≈ 105 ticks. Por eso RR dio tiempos casi iguales en las dos ejecuciones (105 y 108).
- **Con MLFQ**, los turnos son de 5, 10 y 15 ticks, y la recuperación ocurre cada 100 ticks contados desde que arranca xv6, no desde que empieza la prueba. Por eso el resultado depende de en qué punto de su recorrido está cada hijo cuando llega la recuperación, y de cuántos ticks le faltan al trabajo cuando se acaba un turno:
  - En la ejecución con trazas, la prueba empezó en el tick 1055 y la primera recuperación llegó 45 ticks después. El trabajo 1 terminó en 95 ticks, 13 menos que con RR. Fue el primero en cada ronda y, después de la recuperación del tick 1100, terminó su trabajo en su primer turno en Q2 (`EXIT used=5` en el tick 1150).
  - En la medición sin trazas, la prueba empezó en el tick 283 y la primera recuperación llegó 17 ticks después. El trabajo 1 tardó 122 ticks, 17 más que con RR. Esa ejecución no tiene trazas, así que no podemos ver directamente qué pasó. Sin embargo, si aplicamos a mano las reglas de la sección 3 suponiendo que el trabajo 1 necesitó unos 37 ticks de CPU, obtenemos exactamente 122:

    | Tick (estimado) | Qué ocurre |
    |---|---|
    | 284–299 | Los tres hijos usan sus 5 ticks en Q0 y bajan a Q1. |
    | 300 | Recuperación: el trabajo 1 llevaba 1 tick en Q1 y vuelve a Q0. |
    | 300–375 | Los tres pasan por Q0 y Q1 y llegan a Q2. |
    | 375–390 | El trabajo 1 usa sus 15 ticks en Q2 cuando **le falta 1 tick** para terminar, y pasa al final de Q2, detrás de los trabajos 2 y 3. |
    | 390–400 | Se ejecuta el trabajo 2 hasta la recuperación del tick 400. |
    | 400–405 | La nueva Q0 es [3, 1, 2]: el trabajo 3 se ejecuta 5 ticks. |
    | 406 | El trabajo 1 usa su último tick y termina, 122 ticks después de empezar, igual que en la medición. |

    El tiempo de CPU que necesitan 1000 unidades de cálculo varía uno o dos ticks entre ejecuciones (ver 7.4). Con MLFQ, esa pequeña diferencia decide si un proceso termina dentro de su turno o si tiene que esperar a que los demás usen el suyo.
- El trabajo 2 terminó igual o algo antes con MLFQ (3 ticks menos en la medición y 18 menos con trazas). Después de que termina el trabajo 1, comparte Q2 solo con el trabajo 3, en turnos de 15 ticks.
- En esta prueba no hay procesos interactivos ni que esperen entrada o salida, que son los que MLFQ busca favorecer. Los tres hijos se comportan igual: bajan de cola al mismo ritmo y la recuperación los devuelve juntos a Q0. Por eso las diferencias que observamos se deben al tamaño de los turnos, al lugar de cada hijo en la cola y al momento en que llega la recuperación respecto al inicio de la prueba.

### 7.4 Limitaciones de la medición

- Tenemos una ejecución válida por planificador. En QEMU, los ticks siguen el reloj real del computador anfitrión, así que la cantidad de cálculo que cabe en un tick depende de qué tan ocupado esté el computador. Lo notamos en el trabajo 1: necesitó unos 35 ticks de CPU en la ejecución con trazas y unos 37 en la medición sin trazas.
- Como la recuperación se cuenta desde el arranque, el momento en que escribimos el comando cambia cuándo llega la recuperación durante la prueba y, con ello, los tiempos de MLFQ.
- El consumo se cuenta en ticks completos: el tick se le cobra entero al proceso que se está ejecutando cuando llega la interrupción del reloj.
- Con `TRACE=0`, el kernel sigue imprimiendo el resumen `[medicion]` de cada proceso. Además, RR cambia de proceso en cada tick, mucho más seguido que MLFQ. Ambos efectos son pequeños comparados con los tiempos medidos.

## 8. Limitaciones y problemas conocidos

- La prueba solo usa procesos que hacen cálculos. No muestra cómo se comportan los procesos interactivos ni demuestra en general que ningún proceso pueda quedarse sin CPU indefinidamente.
- Algunas reglas las verificamos revisando el código, porque la prueba no las ejercita:
  - Desalojo por prioridad (3.6): durante la prueba nunca aparece un proceso de mayor prioridad mientras otro se ejecuta, porque el padre solo despierta cuando un hijo termina.
  - Cesión voluntaria de la CPU (`yield()`): ninguna llamada al sistema la usa.
- Que un proceso conserve su nivel y su consumo al bloquearse y despertar lo observamos en el padre (sección 6.5). Los hijos no llegan a bloquearse en `read`, porque el padre escribe los 3 bytes antes de que se ejecuten.
- Solo la CPU 0 aplica la recuperación, y solo alcanza al proceso que se está ejecutando en esa CPU. El enunciado no exige soporte para varias CPU; con `CPUS=3` el kernel MLFQ funciona y pasa `usertests`, pero los procesos que se estén ejecutando en las otras CPU no reciben la recuperación.
- Con `TRACE=1`, las trazas del kernel pueden quedar en la misma línea que el prompt `$` de xv6.
- Los logs también incluyen las trazas del arranque de xv6 (pid 1 y 2) y las recuperaciones que ocurren mientras xv6 espera el comando. Los eventos de la prueba empiezan en la línea donde aparece `mlfqtest 1000`.

## 9. Referencias y herramientas utilizadas

- Repositorio oficial xv6-riscv: <https://github.com/mit-pdos/xv6-riscv>.
- R. Cox, F. Kaashoek, R. Morris. *xv6: a simple, Unix-like teaching operating system*, capítulo de planificación: <https://mit-pdos.github.io/xv6-riscv-book/sched.html>.
- R. Arpaci-Dusseau, A. Arpaci-Dusseau. *Operating Systems: Three Easy Pieces*, capítulo MLFQ: <https://research.cs.wisc.edu/wind/OSTEP/cpu-sched-mlfq.pdf>.
- `user/mlfqtest.c`: código de referencia del enunciado, sin cambios.
- Claude (Anthropic), asistente de IA. Lo usamos como tutor y revisor, no como autor de la solución. Primero leímos el enunciado con su ayuda: le pedimos que explicara las partes difíciles, como el *priority boost* o qué significa "contabilizar primero el tick", y contrastamos su resumen con nuestra propia lectura. Antes de modificar xv6 le preguntamos cómo funcionan `scheduler()`, `sched()`, `yield()`, `sleep()`/`wakeup()` y la interrupción del reloj, y qué cerrojos intervienen en cada punto, y leímos el código con esas explicaciones al lado. El diseño lo hicimos nosotros: cómo representar las colas, dónde contar los ticks y dónde aplicar la recuperación. Después le pedimos que buscara fallas, por ejemplo si podía haber un *deadlock* o qué pasaba si el boost coincidía con el fin del quantum. Implementamos una regla a la vez. Cuando algo fallaba (un `panic`, un error de compilación o una traza inesperada), le mostramos el error para que nos ayudara a diagnosticarlo, no para que nos diera el código corregido. Los fragmentos pequeños que nos sugirió, como la cola circular, los adaptamos y los revisamos línea por línea. Le delegamos tareas mecánicas que no aportaban al aprendizaje: las validaciones con `$(error)` del `Makefile`, los comandos con `tee`, la instalación de WSL y la configuración de Git. Los logs los interpretamos primero nosotros, y luego le preguntamos si nuestras conclusiones eran correctas o si se nos escapaba algo, como el efecto de la fase del boost en los tiempos. Redactamos el reporte nosotros y le pedimos que revisara la claridad y señalara afirmaciones que los logs no respaldaran. Por último, lo usamos para preparar la sustentación con preguntas difíciles sobre nuestro propio código.

## 10. Video de sustentación

**[PENDIENTE: enlace]**
