// SPDX-License-Identifier: MIT
// Cross-task reads use the native XNU VM API, outside task/scheduler locks.
// A user-page fault can block this isolated capture worker, never the monitor.
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/simple_lock.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <kern/misc_protos.h>
#include <machine/machine_routines.h>
#include <arm/thread.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <kern/processor.h>
#include <vm/vm_map.h>
#if __has_include(<vm/vm_map_xnu.h>)
#include <vm/vm_map_xnu.h>
#endif
#include <ipc/ipc_space.h>
#include <ipc/ipc_port.h>
#include <string.h>
// The stuck-thread scan reads the VM object or page a thread waits for, on kernels whose VM waits have block hints of their own
// (they came before the page sleep with an inheritor, which has a macro to test).
#if __has_include(<vm/vm_object_internal.h>) && __has_include(<vm/vm_pageout_xnu.h>)
#include <vm/vm_options.h>
#endif
#if defined(PAGE_SLEEP_WITH_INHERITOR)
#define BT_STUCK_VM 1
#include <kern/block_hint.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/vm_pageout_xnu.h>
#include <vm/vm_protos_internal.h>
#else
#define BT_STUCK_VM 0
#endif
#if defined(__arm64e__)
#include <ptrauth.h>
#define BT_USER_ADDRESS_BITS 47
#define BT_STRIP_USER_PC(value) ((uint64_t)ptrauth_strip((void *)(uintptr_t)(value), ptrauth_key_return_address))
#endif
#include "BootUiTraceCore.h"
#include "BootLatencyTrace.h"
#include "BootSpringBoardProfile.h"
extern void proc_name(int pid, char *buf, int size);   // bsd/sys/proc.h; the header itself clashes with the Mach types used here
extern int proc_selfpid(void);
#include "BootUiTraceDetails.h"
static struct bt_entry samples[BT_MAX_THREADS];
// Hot threads: the context-switch rate of each sampled thread between two snapshots, so a thread that is woken hundreds of times a second
// shows even though every single stack sample finds it idle in mach_msg.
// CPU rows: each thread's run time (user and system, xnu's recount) between two snapshots, so the threads that actually burn a frame's time
// show by name of their stacks, which the interrupt-driven profile cannot weigh (it samples at interrupts, not at a fixed rate).
extern uint64_t recount_thread_time_mach(struct thread *thread);
static uint64_t sample_tid[BT_MAX_THREADS],sample_cpu[BT_MAX_THREADS];static uint32_t sample_cs[BT_MAX_THREADS];
struct bt_prev {uint64_t tid,at,cpu;uint32_t cs;};
#define BT_HOT 4
#define BT_HOT_MIN_RATE 50
#define BT_HOT_FRAMES 18
#define BT_KFRAMES 12
#define BT_CPU 4
struct bt_hotrow {unsigned rate,cpu;char role;int peer;uint64_t tid,pc,lr,frames[BT_HOT_FRAMES],kernel[BT_KFRAMES];unsigned state,hint;int pri;uint64_t event,trap,args[3];};
static uint64_t sample_k[BT_MAX_THREADS][BT_KFRAMES],sample_event[BT_MAX_THREADS];
static unsigned sample_state[BT_MAX_THREADS],sample_hint[BT_MAX_THREADS];static int sample_pri[BT_MAX_THREADS];
// All callers hold sched_lock. Switch-out can detach the stack before it takes
// that lock and clears TH_RUN, even after the thread has set TH_WAIT.
static void bt_kernel_stack_n(thread_t thread,uint64_t *out,unsigned count) {
 memset(out,0,count*sizeof(uint64_t));
 if((thread->state & (TH_WAIT|TH_RUN|TH_TERMINATE|TH_TERMINATE2)) != TH_WAIT)return;
 const uintptr_t low=thread->kernel_stack,size=kernel_stack_size;
 if(!low)return;
 thread_kernel_state_t state=thread_get_kernel_state(thread);
 if(!state || size<sizeof(*state) || (uintptr_t)state<low || (uintptr_t)state-low>size-sizeof(*state))return;
 uint64_t fp=state->machine.ss.fp;out[0]=state->machine.ss.lr;
 for(unsigned i=1;i<count && fp>=low && fp-low<=size-16 && !(fp&15);++i) {
  const uint64_t *frame=(const uint64_t *)fp;out[i]=frame[1];
  const uint64_t next=frame[0];if(next<=fp)break;fp=next;
 }
}
static void bt_kernel_stack(thread_t thread,uint64_t *out) {bt_kernel_stack_n(thread,out,BT_KFRAMES);}
#define BT_ROLES 4
static struct bt_main draft_main[BT_ROLES],published_main[BT_ROLES];
static struct bt_prev hot_prev[BT_ROLES][BT_MAX_THREADS];
static struct bt_hotrow hot_draft[BT_ROLES][BT_HOT],hot_published[BT_ROLES][BT_HOT];
// Threads inside a Mach trap other than mach_msg (vm_deallocate, semaphore_wait): kept apart from the hot ones so a busy role cannot crowd
// them out (int-235: four work-queue threads took every hot slot of backboardd while its render thread sat in vm_deallocate).
#define BT_TRAPPED 3
static struct bt_hotrow trap_draft[BT_ROLES][BT_TRAPPED],trap_published[BT_ROLES][BT_TRAPPED];
static struct bt_hotrow cpu_draft[BT_ROLES][BT_CPU],cpu_published[BT_ROLES][BT_CPU];
static struct bt_groups draft,published;
static unsigned trace_lock;
static char draft_names[BT_ROLES][32],published_names[BT_ROLES][32];
static unsigned draft_pid[BT_ROLES],published_pid[BT_ROLES],draft_slide[BT_ROLES],published_slide[BT_ROLES];
static unsigned draft_busy,published_busy,draft_omitted,published_omitted;
char boot_ui_trace_rows[BT_ROWS][120],boot_ui_trace_label[120];
unsigned boot_ui_trace_ready,boot_ui_trace_groups,boot_ui_trace_threads,boot_ui_trace_pages;
volatile unsigned boot_ui_trace_phase,boot_ui_trace_index;

void boot_ui_trace_begin(void) {
 memset(draft_main,0,sizeof(draft_main));memset(hot_draft,0,sizeof(hot_draft));memset(trap_draft,0,sizeof(trap_draft));memset(cpu_draft,0,sizeof(cpu_draft));
 memset(&draft,0,sizeof(draft));memset(draft_pid,0,sizeof(draft_pid));
 memset(draft_slide,0,sizeof(draft_slide));memset(draft_names,0,sizeof(draft_names));
 draft_busy=0;draft_omitted=0;boot_ui_trace_phase=1;
}
static int read_user(void *context,uint64_t address,void *bytes,unsigned size) {
 return vm_map_read_user((vm_map_t)context,address,bytes,size)!=KERN_SUCCESS;
}
static void lookup_peer(struct bt_entry *e,ipc_space_t space) {
 e->peer=-1;e->peer_code=1;
 if(e->trap!=UINT64_MAX-46)return;
 e->peer_code=2;if(!(unsigned)e->regs[3])return;
 e->peer_code=3;if(!space)return;
 ipc_port_t port=IP_NULL;e->peer_code=4;
 if(ipc_port_translate_send(space,(unsigned)e->regs[3],&port)!=KERN_SUCCESS)return;
 e->peer=ipc_port_get_receiver_task_locked(port,NULL);e->peer_code=(e->regs[1]&1)?0:5;ip_mq_unlock(port);
}
void boot_ui_trace_task(task_t task,unsigned index,int pid,const char *name,unsigned slide) {
 if(!ml_get_interrupts_enabled()){++draft_busy;return;}
 if(index<1 || index>BT_ROLES)return;
 unsigned role=index-1;
 draft_pid[role]=(unsigned)pid;draft_slide[role]=slide;
 strlcpy(draft_names[role],name,sizeof(draft_names[role]));
 if(!task_lock_try(task)){++draft_busy;return;}
 vm_map_t map=task->map;
 if(!map){task_unlock(task);++draft_busy;return;}
 vm_map_reference(map);
 ipc_space_t space=task->itk_space;if(space)is_reference(space);
 uint64_t images=task_get_all_image_info_addr(task);
 unsigned count=0,visited=0;thread_t thread;
 queue_iterate(&task->threads,thread,thread_t,task_threads) {
  if(visited++>=BT_MAX_THREADS){draft_omitted+=(unsigned)task->thread_count-BT_MAX_THREADS;break;}
  bool irq=ml_set_interrupts_enabled(false);
  if(!simple_lock_try(&thread->sched_lock,&thread_lck_grp)){++draft_busy;ml_set_interrupts_enabled(irq);continue;}
  arm_saved_state_t *state=thread->machine.upcb;
  if(state && is_saved_state64(state)) {
   struct bt_entry *e=&samples[count];memset(e,0,sizeof(*e));sample_tid[count]=thread->thread_id;sample_cs[count]=thread->c_switch;sample_cpu[count]=recount_thread_time_mach(thread);bt_kernel_stack(thread,sample_k[count]);sample_event[count]=(uint64_t)thread->wait_event;sample_state[count]=(unsigned)thread->state;sample_hint[count]=(unsigned)thread->block_hint;sample_pri[count]=thread->sched_pri;++count;
   e->index=visited;e->role=role?"BSTU"[role&3]:(!strcmp(name,"chronod")?'C':(!strcmp(name,"liveactivitiesd")?'L':'B'));
   e->pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(state));e->lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(state));
   e->fp=(uint64_t)get_saved_state_fp(state);
   e->trap=(uint64_t)get_saved_state_reg(state,16);
   for(unsigned reg=0;reg<8;++reg)e->regs[reg]=(uint64_t)get_saved_state_reg(state,reg);
   if((e->pc && !bt_user(e->pc,4)) || (e->lr && !bt_user(e->lr,4)))e->error=2;
  }
  thread_unlock(thread);ml_set_interrupts_enabled(irq);
 }
 task_unlock(task);
 // No thread pointers or suspended threads survive collection. The copied FP
 // can race with a running task, so malformed/changed chains are reported.
 for(unsigned i=0;i<count;++i) {
  boot_ui_trace_phase=role?5:4;boot_ui_trace_index=samples[i].index;
  lookup_peer(&samples[i],space);
  boot_ui_trace_phase=role?3:2;
  if(samples[i].index==1) {
   struct bt_main *main=&draft_main[role];main->entry=samples[i];main->pid=pid;main->slide=slide;
   memcpy(main->kernel,sample_k[i],sizeof(main->kernel));main->kevent=sample_event[i];main->kstate=sample_state[i];main->khint=sample_hint[i];
   if(!main->entry.error)bt_walk_n(&main->entry,read_user,map,main->frames,32);
   main->error=main->entry.error;
   uint64_t info[2]={0},image[3]={0};main->image_error=1;
   if(bt_user(images,sizeof(info)) && !read_user(map,images,info,sizeof(info)) &&
      (unsigned)(info[0]>>32) && bt_user(info[1],sizeof(image)) &&
      !read_user(map,info[1],image,sizeof(image)) && bt_user(image[0],32)) {
    main->image=image[0];main->image_error=0;
   }
  }
  if(!samples[i].error)bt_walk(&samples[i],read_user,map);
  bt_add(&draft,&samples[i]);
 }
 {
  // Rates against the previous snapshot of the same thread; the four hottest of the role are kept with their stacks.
  const uint64_t now=mach_absolute_time();
  for(unsigned i=0;i<count;++i) {
   struct bt_prev *slot=NULL,*free_slot=NULL;
   for(unsigned k=0;k<BT_MAX_THREADS;++k) {
    if(hot_prev[role][k].tid==sample_tid[i]){slot=&hot_prev[role][k];break;}
    if(!free_slot && !hot_prev[role][k].tid)free_slot=&hot_prev[role][k];
   }
   unsigned rate=0,cpu=0;
   if(slot && now>slot->at) {
    uint64_t ns=0;absolutetime_to_nanoseconds(now-slot->at,&ns);
    const uint32_t switches=sample_cs[i]-slot->cs;
    rate=ns?(unsigned)((uint64_t)switches*UINT64_C(1000000000)/ns):0;
    uint64_t ran=0;if(sample_cpu[i]>slot->cpu)absolutetime_to_nanoseconds(sample_cpu[i]-slot->cpu,&ran);
    cpu=ns?(unsigned)(ran*1000/ns):0;   /* per mille of one core */
   }
   if(cpu>=10) {
    unsigned at=BT_CPU;
    for(unsigned h=0;h<BT_CPU;++h)if(cpu>cpu_draft[role][h].cpu){at=h;break;}
    if(at<BT_CPU) {
     for(unsigned h=BT_CPU-1;h>at;--h)cpu_draft[role][h]=cpu_draft[role][h-1];
     struct bt_hotrow *row=&cpu_draft[role][at];memset(row,0,sizeof(*row));
     row->rate=rate;row->cpu=cpu;row->role=samples[i].role;row->peer=samples[i].peer;row->tid=sample_tid[i];
     row->pc=samples[i].pc;row->lr=samples[i].lr;
     memcpy(row->kernel,sample_k[i],sizeof(row->kernel));row->event=sample_event[i];row->state=sample_state[i];row->hint=sample_hint[i];row->pri=sample_pri[i];
     {struct bt_entry deep=samples[i];deep.error=0;bt_walk_n(&deep,read_user,map,row->frames,BT_HOT_FRAMES);}
    }
   }
   const int64_t trap=(int64_t)samples[i].trap;
   if(trap<0 && trap!=-31 && trap!=-47) {
    for(unsigned t=0;t<BT_TRAPPED;++t) {
     struct bt_hotrow *row=&trap_draft[role][t];if(row->tid)continue;
     row->rate=rate?rate:1;row->role=samples[i].role;row->peer=samples[i].peer;row->tid=sample_tid[i];
     row->pc=samples[i].pc;row->lr=samples[i].lr;
     memcpy(row->kernel,sample_k[i],sizeof(row->kernel));row->event=sample_event[i];row->state=sample_state[i];row->hint=sample_hint[i];row->pri=sample_pri[i];
     row->trap=samples[i].trap;for(unsigned a=0;a<3;++a)row->args[a]=samples[i].regs[a];
     {struct bt_entry deep=samples[i];deep.error=0;bt_walk_n(&deep,read_user,map,row->frames,BT_HOT_FRAMES);}
     break;
    }
   }
   {
    if(rate>=BT_HOT_MIN_RATE) {
     unsigned at=BT_HOT;
     for(unsigned h=0;h<BT_HOT;++h)if(rate>hot_draft[role][h].rate){at=h;break;}
     if(at<BT_HOT) {
      for(unsigned h=BT_HOT-1;h>at;--h)hot_draft[role][h]=hot_draft[role][h-1];
      struct bt_hotrow *row=&hot_draft[role][at];memset(row,0,sizeof(*row));
      row->rate=rate;row->role=samples[i].role;row->peer=samples[i].peer;row->tid=sample_tid[i];
      row->pc=samples[i].pc;row->lr=samples[i].lr;
      memcpy(row->kernel,sample_k[i],sizeof(row->kernel));row->event=sample_event[i];row->state=sample_state[i];row->hint=sample_hint[i];row->pri=sample_pri[i];
      {struct bt_entry deep=samples[i];deep.error=0;bt_walk_n(&deep,read_user,map,row->frames,BT_HOT_FRAMES);}   /* deeper than the grouped 8 frames: names the thread */
     }
    }
   }
   if(!slot)slot=free_slot?free_slot:&hot_prev[role][i%BT_MAX_THREADS];
   slot->tid=sample_tid[i];slot->cs=sample_cs[i];slot->cpu=sample_cpu[i];slot->at=now;
  }
 }
 if(space)is_release(space);
 vm_map_deallocate(map);boot_ui_trace_phase=1;
}
void boot_ui_trace_publish(void) {
 if(!__atomic_exchange_n(&trace_lock,1,__ATOMIC_ACQUIRE)) {
  published=draft;memcpy(published_main,draft_main,sizeof(draft_main));memcpy(hot_published,hot_draft,sizeof(hot_draft));memcpy(trap_published,trap_draft,sizeof(trap_draft));memcpy(cpu_published,cpu_draft,sizeof(cpu_draft));memcpy(published_pid,draft_pid,sizeof(draft_pid));
  memcpy(published_slide,draft_slide,sizeof(draft_slide));memcpy(published_names,draft_names,sizeof(draft_names));
  published_busy=draft_busy;published_omitted=draft_omitted;
  __atomic_store_n(&trace_lock,0,__ATOMIC_RELEASE);
 }
 boot_ui_trace_phase=0;
}
// The live banner's view of one traced role (1 = the boot-ui-focus2 process, SpringBoard): with detail, the main thread's saved registers and
// its first 24 frame-pointer return addresses, then every other thread group; without, a name row and every group including the main
// thread's. A group row is its Mach peer (pid of the receiver it sends to, -1 none), PC, LR and first 7 frames; groups without a user frame
// chain (idle workqueue threads) are left out. Raw hex user addresses; cache+ is the shared cache slide and image the main executable's
// header. Returns the number of rows written (0 while the trace is being published).
unsigned boot_ui_trace_role_rows(unsigned role,char rows[][120],unsigned max,unsigned detail) {
 if(role>=BT_ROLES || max<6 || __atomic_exchange_n(&trace_lock,1,__ATOMIC_ACQUIRE))return 0;
 unsigned n=0;const struct bt_main *m=&published_main[role];const struct bt_entry *e=&m->entry;const char c=bt_role_char(role,m);
 if(m->pid && detail) {
  snprintf(rows[n++],120,"STK%c p%d cache+%x image=%llx pc=%llx lr=%llx fperr=%u peer=%d/e%u",c,m->pid,m->slide,m->image,e->pc,e->lr,m->error,
   e->peer,e->peer_code);
  snprintf(rows[n++],120,"STK%c trap=%lld x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx",c,(long long)e->trap,e->regs[0],e->regs[1],e->regs[2],
   e->regs[3],e->regs[4]);
  for(unsigned row=0;row<3;++row) {
   int at=snprintf(rows[n],120,"STK%c %02u",c,row*8+1);
   for(unsigned i=0;i<8 && at>0 && at<119;++i)at+=snprintf(rows[n]+at,120-at," %llx",m->frames[row*8+i]);
   ++n;
  }
  // The kernel side of the same sample (macOS run38: loginwindow's main thread stayed at one load from the shared cache for minutes).
  if(n<max)snprintf(rows[n++],120,"STK%c kern st=%x hint=%u ev=%llx",c,m->kstate,m->khint,(unsigned long long)VM_KERNEL_UNSLIDE_OR_PERM(m->kevent));
  for(unsigned row=0;row<2 && n<max && m->kernel[row*6];++row) {
   int at=snprintf(rows[n],120,"STK%c k%02u",c,row*6+1);
   for(unsigned i=0;i<6 && at>0 && at<119;++i)at+=snprintf(rows[n]+at,120-at," %llx",(unsigned long long)VM_KERNEL_UNSLIDE(m->kernel[row*6+i]));
   ++n;
  }
 } else if(published_pid[role]) {
  snprintf(rows[n++],120,"STK%c %.31s p%u cache+%x image=%llx",c,published_names[role],published_pid[role],published_slide[role],m->image);
 }
 for(unsigned g=0;g<published.count && n<max;++g) {
  const struct bt_entry *t=&published.entries[g];
  if(t->role!=c || (detail && t->index==1 && t->count==1) || !t->frames[0])continue;   // a main group of several threads names the others
  // The name of the process this thread waits on (a synchronous XPC or mach_msg to a daemon), so a stall names its peer instead of only a pid.
  char peer[17]="";if(t->peer>0)proc_name(t->peer,peer,sizeof peer);
  int at=snprintf(rows[n],120,"STK%c#%u x%u p%d(%.12s) %llx %llx",t->role,t->index,t->count,t->peer,peer,t->pc,t->lr);
  for(unsigned i=0;i<7 && at>0 && at<119;++i)at+=snprintf(rows[n]+at,120-at," %llx",t->frames[i]);
  ++n;
  // detail 2 (the boot log): the group's next frames in a row of their own, so a thread blocked in a lock or a sync wait shows who called it.
  if(detail>=2 && t->frames[7] && n<max) {
   int more=snprintf(rows[n],120,"STK%c#%u+",t->role,t->index);
   for(unsigned i=7;i<BT_FRAMES && t->frames[i] && more>0 && more<108;++i)more+=snprintf(rows[n]+more,120-more," %llx",t->frames[i]);
   ++n;
  }
 }
 __atomic_store_n(&trace_lock,0,__ATOMIC_RELEASE);
 return n;
}
// One thread's rows: its head (TRP for a trapped thread, HOT for a hot one), deeper frames, kernel frames and trap arguments.
static unsigned hot_row(const struct bt_hotrow *r,unsigned pid,char rows[][120],unsigned n,unsigned max) {
 int at=r->cpu?snprintf(rows[n],120,"CPU%c p%u tid=%llx cpu=%u/1000 sw/s=%u pc=%llx lr=%llx",r->role?r->role:'?',pid,r->tid,r->cpu,r->rate,r->pc,r->lr):
  snprintf(rows[n],120,"%s%c p%u tid=%llx sw/s=%u peer=%d pc=%llx lr=%llx",r->trap&&(int64_t)r->trap<0&&r->trap!=(uint64_t)-31&&r->trap!=(uint64_t)-47?"TRP":"HOT",
  r->role?r->role:'?',pid,r->tid,r->rate,r->peer,r->pc,r->lr);
 for(unsigned i=0;i<4 && at>0 && at<119;++i)at+=snprintf(rows[n]+at,120-at," %llx",r->frames[i]);
 ++n;
 if(n<max) {
  int more=snprintf(rows[n],120,"HOT+ %llx",r->tid);
  for(unsigned i=4;i<BT_HOT_FRAMES && more>0 && more<110;++i)more+=snprintf(rows[n]+more,120-more," %llx",r->frames[i]);
  ++n;
 }
 if(n<max && r->kernel[0]) {
  int kernel=snprintf(rows[n],120,"HOTK %llx st=%x hint=%u pri=%d ev=%llx",r->tid,r->state,r->hint,r->pri,r->event);
  for(unsigned i=0;i<BT_KFRAMES && kernel>0 && kernel<105;++i)kernel+=snprintf(rows[n]+kernel,120-kernel," %llx",r->kernel[i]);
  ++n;
 }
 if(n<max && r->trap)snprintf(rows[n++],120,"HOTR %llx trap=%lld x0=%llx x1=%llx x2=%llx",r->tid,(long long)r->trap,r->args[0],r->args[1],r->args[2]);
 return n;
}
// The hottest threads of every traced role (context switches per second between the last two snapshots, at least BT_HOT_MIN_RATE), then
// the threads inside a Mach trap other than mach_msg (TRP rows): thread id, Mach peer, PC, LR, frames, kernel frames and trap arguments.
// Returns the number of rows (0 while the trace is being published).
unsigned boot_ui_trace_hot_rows(char rows[][120],unsigned max) {
 if(__atomic_exchange_n(&trace_lock,1,__ATOMIC_ACQUIRE))return 0;
 unsigned n=0;
 for(unsigned role=0;role<BT_ROLES;++role)
  for(unsigned t=0;t<BT_TRAPPED && n<max;++t)if(trap_published[role][t].tid)n=hot_row(&trap_published[role][t],published_pid[role],rows,n,max);
 for(unsigned role=0;role<BT_ROLES;++role)
  for(unsigned h=0;h<BT_HOT && n<max;++h)if(hot_published[role][h].rate)n=hot_row(&hot_published[role][h],published_pid[role],rows,n,max);
 for(unsigned role=0;role<BT_ROLES;++role)
  for(unsigned h=0;h<BT_CPU && n<max;++h)if(cpu_published[role][h].cpu)n=hot_row(&cpu_published[role][h],published_pid[role],rows,n,max);
 __atomic_store_n(&trace_lock,0,__ATOMIC_RELEASE);
 return n;
}
// The process a traced role is waiting on: the first of its thread groups that sends a Mach message to another task (peer above launchd,
// not itself). 0 = none, -1 = the trace is being published (keep the previous answer).
int boot_ui_trace_role_peer(unsigned role) {
 if(role>=BT_ROLES || __atomic_exchange_n(&trace_lock,1,__ATOMIC_ACQUIRE))return -1;
 const char c=bt_role_char(role,&published_main[role]);int own=(int)published_pid[role],found=0;
 for(unsigned g=0;g<published.count && !found;++g) {
  const struct bt_entry *t=&published.entries[g];
  if(t->role==c && t->peer>1 && t->peer!=own && !t->peer_code)found=t->peer;
 }
 __atomic_store_n(&trace_lock,0,__ATOMIC_RELEASE);
 return own?found:0;
}
void boot_ui_trace_snapshot(unsigned seconds) {
 if(__atomic_exchange_n(&trace_lock,1,__ATOMIC_ACQUIRE))return;
 unsigned groups_pages=(published.count+BT_ROWS-1)/BT_ROWS;if(!groups_pages)groups_pages=1;
 unsigned main_pages=0;
 if(published_main[0].pid || published_main[1].pid)main_pages=1;
 if(published_main[2].pid || published_main[3].pid)main_pages=2;
 unsigned pages=groups_pages+main_pages;
 unsigned page=(seconds/8)%pages;
 if(page>=groups_pages)bt_main_rows(published_main,(page-groups_pages)*2,boot_ui_trace_rows);
 else bt_rows(&published,page,boot_ui_trace_rows);
 snprintf(boot_ui_trace_label,sizeof(boot_ui_trace_label),
  "STACK64 %u/%u %c=p%u+%x S=p%u+%x T=p%u U=p%u T%u G%u b%u o%u rd%u %s",
  page+1,pages,!strcmp(published_names[0],"chronod")?'C':(!strcmp(published_names[0],"liveactivitiesd")?'L':'B'),published_pid[0],published_slide[0],published_pid[1],published_slide[1],published_pid[2],published_pid[3],
  published.threads,published.count,published_busy,published_omitted,published.read_failures,
  page>=groups_pages?"MAIN32":"PC/LR/FP8; last=MAIN32");
 boot_ui_trace_ready=published.threads!=0;boot_ui_trace_groups=published.count;
 boot_ui_trace_threads=published.threads;boot_ui_trace_pages=pages;
 __atomic_store_n(&trace_lock,0,__ATOMIC_RELEASE);
}
// One kernel thread found by its name (a driver asks for its network input thread when that stops taking packets): state, block hint,
// priority, wait event and up to BT_KFRAMES kernel return addresses, unslid where they lie in the kernel. 0 when found, -1 when busy or absent.
int boot_kthread_report(const char *name,char *out,unsigned size) {
 out[0]=0;
 if(!task_lock_try(kernel_task))return -1;
 int found=-1;thread_t thread;
 queue_iterate(&kernel_task->threads,thread,thread_t,task_threads) {
  char tn[64];tn[0]=0;thread_get_thread_name(thread,tn);
  if(strcmp(tn,name))continue;
  uint64_t frames[BT_KFRAMES];unsigned state=0,hint=0,stack=0;int pri=0,runq=-1,last=-1,bound=-1,chosen=-1;uint64_t event=0;
  bool irq=ml_set_interrupts_enabled(false);
  if(simple_lock_try(&thread->sched_lock,&thread_lck_grp)) {
   bt_kernel_stack(thread,frames);state=(unsigned)thread->state;hint=(unsigned)thread->block_hint;pri=thread->sched_pri;event=(uint64_t)thread->wait_event;
   processor_t q=thread_get_runq_locked(thread);if(q)runq=q->cpu_id;
   if(thread->last_processor)last=thread->last_processor->cpu_id;
   if(thread->bound_processor)bound=thread->bound_processor->cpu_id;
   if(thread->chosen_processor)chosen=thread->chosen_processor->cpu_id;
   stack=thread->kernel_stack!=0;
   thread_unlock(thread);found=0;
  }
  ml_set_interrupts_enabled(irq);
  if(found)break;
  // runq: the processor whose run queue holds it (-1 none); last/bound/chosen: processors by cpu id; stk: whether it owns a kernel stack
  // (a thread blocked with a continuation gives its stack away, and its frames are then another thread's)
  int at=snprintf(out,size,"st=%x hint=%u pri=%d ev=%llx runq %d last %d bound %d chosen %d stk %u k",state,hint,pri,
   (unsigned long long)VM_KERNEL_UNSLIDE_OR_PERM(event),runq,last,bound,chosen,stack);
  for(unsigned i=0;i<BT_KFRAMES && frames[i] && at>0 && (unsigned)at<size;++i)at+=snprintf(out+at,size-(unsigned)at," %llx",(unsigned long long)VM_KERNEL_UNSLIDE(frames[i]));
  break;
 }
 task_unlock(kernel_task);
 return found;
}
// The nth kernel thread whose name starts with prefix (IOKit's matching threads, "IOConfigThread_..."): its name, then the same line as
// boot_kthread_report. 0 when found, -1 when busy or when there are fewer.
int boot_kthread_report_nth(const char *prefix,unsigned nth,char *name,unsigned name_size,char *out,unsigned size) {
 out[0]=0;name[0]=0;
 if(!task_lock_try(kernel_task))return -1;
 int found=-1;thread_t thread;unsigned seen=0;const size_t plen=strlen(prefix);
 queue_iterate(&kernel_task->threads,thread,thread_t,task_threads) {
  char tn[64];tn[0]=0;thread_get_thread_name(thread,tn);
  if(strncmp(tn,prefix,plen) || seen++!=nth)continue;
  strlcpy(name,tn,name_size);
  uint64_t frames[BT_KFRAMES]={0};unsigned state=0,hint=0;uint64_t event=0;
  bool irq=ml_set_interrupts_enabled(false);
  if(simple_lock_try(&thread->sched_lock,&thread_lck_grp)) {
   bt_kernel_stack(thread,frames);state=(unsigned)thread->state;hint=(unsigned)thread->block_hint;event=(uint64_t)thread->wait_event;
   thread_unlock(thread);found=0;
  }
  ml_set_interrupts_enabled(irq);
  if(found)break;
  int at=snprintf(out,size,"st=%x hint=%u ev=%llx k",state,hint,(unsigned long long)VM_KERNEL_UNSLIDE_OR_PERM(event));
  for(unsigned i=0;i<BT_KFRAMES && frames[i] && at>0 && (unsigned)at<size;++i)at+=snprintf(out+at,size-(unsigned)at," %llx",(unsigned long long)VM_KERNEL_UNSLIDE(frames[i]));
  break;
 }
 task_unlock(kernel_task);
 return found;
}
// Every other processor asked to check its ASTs again, as the scheduler's own preemption signal does. For a thread that was made runnable
// while the processor meant to run it never took the signal. out: per processor its state, the priority it runs at and the signal bits
// still pending before this one was sent (bits that stay set mean a processor that does not take its interrupts).
unsigned boot_cpu_kick(char *out,unsigned size) {
 out[0]=0;int at=0;unsigned sent=0;
 const bool irq=ml_set_interrupts_enabled(false);
 cpu_data_t *self=getCpuDatap();
 for(int i=0;i<=ml_get_max_cpu_number() && at>=0 && (unsigned)at<size;++i) {
  processor_t p=processor_array[i];if(!p)continue;
  cpu_data_t *cd=processor_to_cpu_datap(p);if(!cd)continue;
  const unsigned pending=cd->cpu_signal;
  at+=snprintf(out+at,size-(unsigned)at,"%sc%d s%d p%d g%x",at?" ":"",p->cpu_id,(int)p->state,p->current_pri,pending);
  if(cd!=self && cpu_signal(cd,SIGPast,NULL,NULL)==KERN_SUCCESS)++sent;
 }
 ml_set_interrupts_enabled(irq);
 return sent;
}

// ---- client sampler: the main threads of the render server's clients, every 4 ms (boot_client_sampler_start) ----
// The slow-frame question after the IPC trace (i981e7e78): the clients sent their next update tens of milliseconds after the previous
// frame, so what do SpringBoard and the other committing processes do in between. A kernel thread takes, every 4 ms and for the first
// thread of each target process: the thread state (TH_RUN 4, TH_WAIT 1; 0x8000 when it sits on a run queue, runnable but not on a CPU),
// priority, context switches, CPU time, wait event, user pc and lr with nine caller frames, and for a thread in mach_msg2 the pid of the
// process its message goes to (-1 otherwise). Records go into a ring that BootDiagExport.c writes as kernel.client.bin; the targets
// with their shared cache slide and main image address go to kernel.rings.txt for symbolization. A blocked thread that has not switched
// since its last record is skipped (a heartbeat once a second), so the ring covers the whole run. Targets are found by name once a second
// and held by a task reference; no lock is held while user memory is read.
struct proc;typedef struct proc *proc_t;   // proc_best_name comes from vm/vm_protos.h
int proc_pid(proc_t);
proc_t proc_find(int);
int proc_rele(proc_t);
task_t proc_task(proc_t);
void proc_iterate(unsigned,int (*)(proc_t,void *),void *,int (*)(proc_t,void *),void *);
void *IOMallocAligned(vm_size_t,vm_offset_t);
// One first-thread sample per selected process and log tick. Do not scan
// all tasks or fault user pages. Report only activity and the IPC receiver PID.
void erhai_ui_wait_snapshot(int pid, const char *expected, uint32_t out[8]);
void erhai_ui_wait_snapshot(int pid, const char *expected, uint32_t out[8]) {
 if(pid<=1 || !ml_get_interrupts_enabled())return;
 proc_t p=proc_find(pid);
 if(!p)return;
 task_t task=NULL;
 if(!strncmp(proc_best_name(p),expected,strlen(expected))) {
  task=proc_task(p);
  if(task)task_reference(task);
 }
 proc_rele(p);
 if(!task)return;
 struct bt_entry e={0};
 ipc_space_t space=NULL;
 if(task_lock_try(task)) {
  thread_t t;
  queue_iterate(&task->threads,t,thread_t,task_threads) {
   bool irq=ml_set_interrupts_enabled(false);
   if(simple_lock_try(&t->sched_lock,&thread_lck_grp)) {
    out[0]=1;out[1]=(unsigned)t->state;out[2]=(unsigned)t->block_hint;out[3]=t->c_switch;
    arm_saved_state_t *ss=t->machine.upcb;
    if((t->state&TH_WAIT) && ss && is_saved_state64(ss)) {
     // X16 may hold the zero-extended w16 spelling of a negative Mach trap.
     e.trap=(uint64_t)(int64_t)(int32_t)get_saved_state_reg(ss,16);
     e.regs[1]=(uint64_t)get_saved_state_reg(ss,1);
     e.regs[3]=(uint64_t)get_saved_state_reg(ss,3);
    }
    thread_unlock(t);
   }
   ml_set_interrupts_enabled(irq);
   break;
  }
  if(e.trap==UINT64_MAX-46) {
   // Preserve only the flags relevant to send/receive, timeout and a
   // synchronous wait. A receive-only sample does not identify a peer.
   out[5]=47;
   out[6]=(uint32_t)e.regs[1]&(MACH_SEND_MSG|MACH_RCV_MSG|MACH_RCV_TIMEOUT|MACH_RCV_SYNC_WAIT);
   if(out[6]&(MACH_SEND_MSG|MACH_RCV_SYNC_WAIT)) {
    space=task->itk_space;
    if(space)is_reference(space);
   }
  }
  task_unlock(task);
 }
 if(space){lookup_peer(&e,space);is_release(space);out[7]=e.peer_code;if(e.peer>0)out[4]=(uint32_t)e.peer;}
 task_deallocate(task);
}
// Stage 3C-4. The logger only consumes published rows. A dedicated worker
// does the bounded user reads and IPC lookups, never a scheduler-locked thread,
// the exception handler, or the UFS log writer. No message bodies or arguments.
#include <ipc/ipc_service_port.h>
#include <kern/sched_prim.h>
extern kern_return_t mach_port_type(ipc_space_t,mach_port_name_t,mach_port_type_t *);
enum { ER_TRAPS=9, ER_DEPTH=10, ER_THREADS=3, ER_ROW=832 };
static const char *const er_targets[]={"CalculatorWidget","WorldClockWidget","LauncherControlExtension"};
enum { ER_FREE, ER_CAPTURE, ER_QUEUED, ER_PUBLISHED };

struct er_trace {
 struct bt_entry bt;
 uint64_t image_info,slide,tid,when,code,subcode;
 uint32_t exception,brk,switches,x26_zero;
 int pid;
};
struct er_trap {
 unsigned state;
 struct er_trace trace;
 vm_map_t map;
 char row[ER_ROW];
};
static struct er_trap er_traps[ER_TRAPS];
static unsigned er_enabled,er_signal,er_omitted;
static unsigned er_settings_state;
static int er_settings_pid;
static char er_settings_rows[ER_THREADS][ER_ROW];
static struct er_trace er_settings_trace[ER_THREADS];

static void er_notify(void) {
 __atomic_store_n(&er_signal,1,__ATOMIC_RELEASE);
 thread_wakeup((event_t)&er_signal);
}
static void er_registers(struct er_trace *r,arm_saved_state_t *ss) {
 r->bt.pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(ss));
 r->bt.lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(ss));
 r->bt.fp=(uint64_t)get_saved_state_fp(ss);
}

// EL0 BRK only. Retain at most the first three traps per selected executable.
// Exception delivery and all policy decisions continue through the original path.
void erhai_widget_breakpoint(void *,uint64_t,uint32_t,uint64_t,uint64_t);
void erhai_widget_breakpoint(void *saved,uint64_t esr,uint32_t exception,uint64_t code,uint64_t subcode) {
 if(!__atomic_load_n(&er_enabled,__ATOMIC_ACQUIRE))return;
 arm_saved_state_t *ss=saved;
 if(!ss || !is_saved_state64(ss))return;
 proc_t p=current_proc();
 if(!p)return;
 const char *name=proc_best_name(p);
 if(!name)return;
 unsigned role=0;
 while(role<3 && strcmp(name,er_targets[role]))++role;
 if(role==3)return;
 task_t task=current_task();
 vm_map_t map=current_map();
 if(!map || task==kernel_task)return;
 for(unsigned i=role*3;i<role*3+3;++i) {
  struct er_trap *slot=&er_traps[i];
  unsigned expected=ER_FREE;
  if(!__atomic_compare_exchange_n(&slot->state,&expected,ER_CAPTURE,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))continue;
  struct er_trace *r=&slot->trace;
  r->when=mach_absolute_time();r->pid=proc_pid(p);r->tid=thread_tid(current_thread());
  r->slide=task->task_shared_region_slide;r->image_info=task_get_all_image_info_addr(task);
  r->exception=exception;r->code=code;r->subcode=subcode;r->brk=(uint32_t)(esr&0xffff);
  er_registers(r,ss);
  // For the pinned 24A446 assertion only, retain one bit. No object,
  // parameter, error text or register address is copied to the log.
  if(r->bt.pc>=r->slide && r->bt.pc-r->slide==0x181edaf54ULL)
   r->x26_zero=get_saved_state_reg(ss,26)==0;
  vm_map_reference(map);slot->map=map;
  __atomic_store_n(&slot->state,ER_QUEUED,__ATOMIC_RELEASE);
  er_notify();
  return;
 }
 __atomic_fetch_add(&er_omitted,1u,__ATOMIC_RELAXED);
}

static uint64_t er_image(vm_map_t map,uint64_t at,uint64_t *span) {
 uint64_t info[2]={0},header=0;
 *span=0;
 if(!bt_user(at,sizeof info) || read_user(map,at,info,sizeof info) || !(info[0]>>32) ||
    !bt_user(info[1],sizeof header) || read_user(map,info[1],&header,sizeof header) || !bt_user(header,32))return 0;
 // Only inspect the first few load commands of the main executable. No
 // backwards scans, path reads or assumptions about neighbouring images.
 uint32_t h[8];
 if(read_user(map,header,h,sizeof h) || h[0]!=0xfeedfacfu || h[3]!=2 || h[5]>65536)return 0;
 uint64_t cursor=header+32,end=cursor+h[5];
 for(unsigned i=0;i<h[4] && i<8 && cursor+8<=end;++i) {
  struct {uint32_t cmd,bytes;char name[16];uint64_t va,size,off;} seg;
  if(!bt_user(cursor,sizeof seg) || read_user(map,cursor,&seg,sizeof seg) ||
     seg.bytes<8 || cursor+seg.bytes>end)break;
  if(seg.cmd==0x19 && seg.bytes>=72 && seg.off==0 && !strncmp(seg.name,"__TEXT",16)) {
   if(seg.size && seg.size<=(UINT64_C(1)<<32))*span=seg.size;
   break;
  }
  cursor+=seg.bytes;
 }
 return header;
}

// C is the offset into the shared cache. M is relative to the main image
// header below the cache. Keep the original PCs when the image is unknown.
static char er_relative(uint64_t address,uint64_t image,uint64_t span,uint64_t slide,uint64_t *offset) {
 const uint64_t base=UINT64_C(0x180000000)+slide;
 if(address>=base && address-base<UINT64_C(0x180000000)) {
  *offset=address-base;return 'C';
 }
 if(image && address>=image && address<base && address-image<span) {
  *offset=address-image;return 'M';
 }
 *offset=0;return '?';
}
static int er_frames(char *row,int pos,struct er_trace *r,vm_map_t map) {
 uint64_t span=0;
 const uint64_t image=er_image(map,r->image_info,&span);
 struct bt_entry *e=&r->bt;
 if(bt_user(e->pc,4) && (!e->lr || bt_user(e->lr,4)))bt_walk_n(e,read_user,map,e->frames,ER_DEPTH);
 else e->error=2;
 if(pos<=0 || pos>=ER_ROW)return 0;
 // ControlAction.init saves the result of constructing INAppIntent in
 // callee-saved x26. Emit only at the verified Swift trap and caller pair.
 if(r->exception==6 && r->code==1 && r->brk==1 && e->pc>=r->slide &&
    e->pc-r->slide==0x181edaf54ULL && e->frames[0]>=r->slide && e->frames[0]-r->slide==0x18bd74b14ULL) {
  pos+=snprintf(row+pos,ER_ROW-(unsigned)pos," x26_zero=%u",r->x26_zero);
  if(pos<=0 || pos>=ER_ROW)return 0;
 }
 uint64_t ns=0;
 absolutetime_to_nanoseconds(r->when,&ns);
 uint64_t po=0,lo=0;
 const char pk=er_relative(e->pc,image,span,r->slide,&po),lk=er_relative(e->lr,image,span,r->slide,&lo);
 pos+=snprintf(row+pos,ER_ROW-(unsigned)pos,
     " at_ms=%llu slide=%llx image=%llx pc=%llx lr=%llx pc_rel=%c+%llx lr_rel=%c+%llx walk=%u frames=",
     ns/1000000,r->slide,image,e->pc,e->lr,pk,po,lk,lo,e->error);
 for(unsigned i=0;i<ER_DEPTH && e->frames[i] && pos>0 && pos<ER_ROW;++i)
  pos+=snprintf(row+pos,ER_ROW-(unsigned)pos,"%s%llx",i?"/":"",e->frames[i]);
 return pos;
}

static void er_port_info(char *row,struct er_trace *r,vm_map_t map,ipc_space_t space,unsigned index) {
 struct bt_entry *e=&r->bt;
 const unsigned flags=(unsigned)e->regs[1];
 const unsigned recv=(flags&MACH_RCV_MSG)?(unsigned)(e->regs[5]>>32):0;
 const unsigned remote=(flags&(MACH_SEND_MSG|MACH_RCV_SYNC_WAIT))?(unsigned)e->regs[3]:0;
 const unsigned msgid=(flags&MACH_SEND_MSG)?(unsigned)(e->regs[4]>>32):0;
 unsigned queued=0,reply=0;
 mach_port_type_t rights=0;
 int peer=-1;
 char label[80]={0},process[34]={0};
 ipc_port_t port=IP_NULL;
 if(space && MACH_PORT_VALID(recv) && mach_port_type(space,recv,&rights)==KERN_SUCCESS &&
    (rights&MACH_PORT_TYPE_RECEIVE) && ipc_port_translate_receive(space,recv,&port)==KERN_SUCCESS) {
  queued=port->ip_messages.imq_msgcount;
  if(ip_is_special_reply_port(port)) {
   reply=1;
   const int owner=ipc_special_reply_get_pid_locked(port);
   if(owner>0)peer=owner;
  }
  ip_mq_unlock(port);
 }
 if(space && MACH_PORT_VALID(remote) && ipc_port_translate_send(space,remote,&port)==KERN_SUCCESS) {
  peer=ip_in_space(port,ipc_space_kernel)?0:ipc_port_get_receiver_task_locked(port,NULL);
#if CONFIG_SERVICE_PORT_INFO
  if(ip_is_any_service_port(port)) {
   ipc_object_label_t obj=ip_label_get(port);
   if(obj.iol_service && obj.iol_service->ispl_service_name)
    strlcpy(label,obj.iol_service->ispl_service_name,sizeof(label));
   ip_mq_unlock_label_put(port,&obj);
  } else ip_mq_unlock(port);
#else
  ip_mq_unlock(port);
#endif
 }
 if(peer>0)proc_name(peer,process,sizeof(process));
 int pos=snprintf(row,ER_ROW,
     "[erhai ipc] pid=%d first=%u tid=%llu switches=%u rcv=%x rights=%x queued=%u special=%u send=%x msgid=%x flags=%x peer=%d process=%s service=%s",
     r->pid,index==0,r->tid,r->switches,recv,rights,queued,reply,remote,msgid,flags,peer,
     process[0]?process:"-",label[0]?label:"-");
 (void)er_frames(row,pos,r,map);
}

// One first thread and, if present, two synchronous waiters. Capture the
// thread state without blocking the scheduler, then release all task locks.
static void er_settings(int pid) {
 for(unsigned j=0;j<ER_THREADS;++j)er_settings_rows[j][0]=0;
 proc_t p=proc_find(pid);
 if(!p)return;
 task_t task=!strcmp(proc_best_name(p),"Preferences")?proc_task(p):NULL;
 if(task)task_reference(task);
 proc_rele(p);
 if(!task)return;
 vm_map_t map=NULL;
 ipc_space_t space=NULL;
 unsigned used=0;
 if(task_lock_try(task)) {
  if(task->active && task->map) {
   map=task->map;vm_map_reference(map);
   space=task->itk_space;if(space)is_reference(space);
   unsigned visited=0;
   thread_t t;
   queue_iterate(&task->threads,t,thread_t,task_threads) {
    if(used>=ER_THREADS || visited==24)break;
    const bool first=visited++==0;
    struct er_trace *r=&er_settings_trace[used];
    memset(r,0,sizeof *r);
    const bool irq=ml_set_interrupts_enabled(false);
    if(simple_lock_try(&t->sched_lock,&thread_lck_grp)) {
     arm_saved_state_t *ss=t->machine.upcb;
     if((t->state&TH_WAIT) && ss && is_saved_state64(ss)) {
      const bool msg=(int32_t)get_saved_state_reg(ss,16)==-47;
      const uint64_t options=msg?(uint64_t)get_saved_state_reg(ss,1):0;
      if(first || ((options&MACH_RCV_MSG) && (options&(MACH_RCV_SYNC_WAIT|MACH_SEND_MSG)))) {
       r->when=mach_absolute_time();r->tid=t->thread_id;r->switches=t->c_switch;r->pid=pid;
       er_registers(r,ss);
       r->bt.regs[1]=options;
       if(msg)for(unsigned k=3;k<=5;++k)r->bt.regs[k]=(uint64_t)get_saved_state_reg(ss,k);
      }
     }
     thread_unlock(t);
    }
    ml_set_interrupts_enabled(irq);
    if(r->pid) {
     r->slide=task->task_shared_region_slide;
     r->image_info=task_get_all_image_info_addr(task);
    }
    if(first || r->pid)++used;
   }
  }
  task_unlock(task);
 }
 task_deallocate(task);
 for(unsigned i=0;i<used;++i) {
  struct er_trace *r=&er_settings_trace[i];
  if(r->pid)er_port_info(er_settings_rows[i],r,map,space,i);
 }
 if(space)is_release(space);
 if(map)vm_map_deallocate(map);
}

// The existing slow worker resolves PIDs once, checks liveness at log
// cadence in diagnostic mode. No filesystem call on the display,
// touch or storage logger thread. Never use an unvalidated stale PID.
static unsigned er_tick,er_profile;
static int er_session[3];
static const char *const er_session_names[]={"SpringBoard","backboardd","Preferences"};
static int er_session_filter(proc_t p,void *unused) {
 (void)unused;
 const char *s=proc_best_name(p);
 return s && (!strcmp(s,"SpringBoard") || !strcmp(s,"backboardd"));
}
static int er_session_found(proc_t p,void *opaque) {
 int *ids=(int *)opaque;
 const char *s=proc_best_name(p);
 if(s)for(unsigned i=0;i<2;++i)if(!strcmp(s,er_session_names[i]))ids[i]=proc_pid(p);
 return 0;
}
static void er_session_tick(void) {
 int ids[2]={0};
 for(unsigned i=0;i<2;++i) {
  int pid=__atomic_load_n(&er_session[i],__ATOMIC_ACQUIRE);
  proc_t p=pid>1?proc_find(pid):NULL;
  if(!p)continue;
  const char *s=proc_best_name(p);
  if(s && !strcmp(s,er_session_names[i]))ids[i]=pid;
  proc_rele(p);
 }
 if(!ids[0] || !ids[1])proc_iterate((1U<<0)|(1U<<2),er_session_found,ids,er_session_filter,NULL);
 for(unsigned i=0;i<2;++i)__atomic_store_n(&er_session[i],ids[i],__ATOMIC_RELEASE);
}
void erhai_desktop_tick(unsigned,unsigned,int);
void erhai_desktop_tick(unsigned frames,unsigned touches,int settings) {
 if(!__atomic_load_n(&er_enabled,__ATOMIC_ACQUIRE))return;
 (void)frames;(void)touches;
 if(!er_profile)return;
 __atomic_store_n(&er_session[2],settings,__ATOMIC_RELEASE);
 __atomic_store_n(&er_tick,1u,__ATOMIC_RELEASE);
 er_notify();
}
static void er_live_start(void);
static int er_live_dump(char *,unsigned);
static int er_fatal_dump(char *,unsigned);
static int er_bb_dump(char *,unsigned);

static void er_worker(void *unused,wait_result_t result) {
 (void)unused;(void)result;
 thread_set_thread_name(current_thread(),"ErhaiUITrace");
 for(;;) {
  assert_wait((event_t)&er_signal,THREAD_UNINT);
  if(!__atomic_exchange_n(&er_signal,0u,__ATOMIC_ACQUIRE))thread_block(THREAD_CONTINUE_NULL);
  else clear_wait(current_thread(),THREAD_AWAKENED);
  if(__atomic_exchange_n(&er_tick,0,__ATOMIC_ACQUIRE))er_session_tick();
  for(unsigned i=0;i<ER_TRAPS;++i) {
   struct er_trap *slot=&er_traps[i];
   if(__atomic_load_n(&slot->state,__ATOMIC_ACQUIRE)!=ER_QUEUED)continue;
   struct er_trace *r=&slot->trace;
   int pos=snprintf(slot->row,ER_ROW,
       "[erhai trap] index=%u name=%s pid=%d tid=%llu exception=%x code=%llx subcode=%llx brk=%x",
       i,er_targets[i/3],r->pid,r->tid,r->exception,r->code,r->subcode,r->brk);
   (void)er_frames(slot->row,pos,r,slot->map);
   vm_map_deallocate(slot->map);slot->map=NULL;
   __atomic_store_n(&slot->state,ER_PUBLISHED,__ATOMIC_RELEASE);
  }
  if(__atomic_load_n(&er_settings_state,__ATOMIC_ACQUIRE)==ER_QUEUED) {
   er_settings(er_settings_pid);
   __atomic_store_n(&er_settings_state,ER_PUBLISHED,__ATOMIC_RELEASE);
  }
 }
}

void erhai_ui_trace_start(void);
void erhai_ui_trace_start(void) {
 thread_t worker=THREAD_NULL;
 if(kernel_thread_start_priority(er_worker,NULL,BASEPRI_KERNEL,&worker)==KERN_SUCCESS) {
  thread_deallocate(worker);
  PE_parse_boot_argn("diag",&er_profile,sizeof er_profile);
  __atomic_store_n(&er_enabled,1u,__ATOMIC_RELEASE);
  if(er_profile==1)er_live_start();
 }
}

// Single consumer, called only by the compact BootLog writer. Trap records are
// immutable after publication and survive message ring wrapping.
int erhai_ui_details(char *buf,unsigned size,int pid);
int erhai_ui_details(char *buf,unsigned size,int pid) {
 int at=snprintf(buf,size,"[erhai trace] enabled=%u dropped=%u\n",__atomic_load_n(&er_enabled,__ATOMIC_ACQUIRE),
                 __atomic_load_n(&er_omitted,__ATOMIC_RELAXED));
 if(!__atomic_load_n(&er_enabled,__ATOMIC_ACQUIRE))return at;
 for(unsigned i=0;i<ER_TRAPS && at>0 && (unsigned)at<size;++i) {
  const struct er_trap *slot=&er_traps[i];
  if(__atomic_load_n(&slot->state,__ATOMIC_ACQUIRE)==ER_PUBLISHED)
   at+=snprintf(buf+at,size-(unsigned)at,"%s\n",slot->row);
 }
 if(__atomic_load_n(&er_settings_state,__ATOMIC_ACQUIRE)==ER_PUBLISHED) {
  for(unsigned i=0;i<ER_THREADS && at>0 && (unsigned)at<size;++i)
   if(er_settings_rows[i][0])at+=snprintf(buf+at,size-(unsigned)at,"%s\n",er_settings_rows[i]);
  __atomic_store_n(&er_settings_state,ER_FREE,__ATOMIC_RELEASE);
 }
 if(er_profile==1 && pid>1 && __atomic_load_n(&er_settings_state,__ATOMIC_ACQUIRE)==ER_FREE) {
  er_settings_pid=pid;
  __atomic_store_n(&er_settings_state,ER_QUEUED,__ATOMIC_RELEASE);
  er_notify();
 }
 if(at>0 && (unsigned)at<size)at+=er_fatal_dump(buf+at,size-(unsigned)at);
 if(er_profile!=1)return at;
 if(at>0 && (unsigned)at<size)at+=er_live_dump(buf+at,size-(unsigned)at);
 if(at>0 && (unsigned)at<size)at+=er_bb_dump(buf+at,size-(unsigned)at);
 return at;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#define CS_TARGETS 2
#else
#define CS_TARGETS 5
#endif
#define CS_RING 262144   // BootDiagExport.c ClientRing
struct cs_rec {uint64_t abs;int32_t pid;uint16_t state;int16_t pri;uint32_t cs;int32_t peer;uint64_t cpu,wait,frames[11];};
_Static_assert(sizeof(struct cs_rec)==128,"client sample");
struct cs_target {int pid;unsigned slide;uint64_t image,seen;char name[32];};   // seen: when the sampler first found it (mach units)
// CPU occupancy at every tick: per CPU the priority of what runs there, whether it is the idle thread (2: the sampler itself, which
// runs there as it reads), and the processor state; a runnable client next to eight busy CPUs is CPU contention. kernel.cpus.bin.
struct cs_cpu {uint64_t abs;int16_t pri[8];uint8_t idle[8],state[8];};
_Static_assert(sizeof(struct cs_cpu)==40,"cpu sample");
#define CS_CPU_RING 65536
struct cs_cpu *boot_cpu_ring;
volatile uint32_t boot_cpu_count;
// Who uses the CPUs: every 100 ms each process's CPU time since the last pass (xnu's recount, user and system), one record for each that
// ran, with its base priority. kernel.ptime.bin; the export names the pids.
struct cs_ptime {uint64_t abs;int32_t pid;uint32_t user_us,system_us;int16_t priority;uint16_t reserved;};
_Static_assert(sizeof(struct cs_ptime)==24,"process time");
#define CS_PTIME_RING 131072   // BootDiagExport.c PtimeRing
struct cs_ptime *boot_ptime_ring;
volatile uint32_t boot_ptime_count;
#include <kern/recount.h>
extern void absolutetime_to_nanoseconds(uint64_t,uint64_t *);
struct cs_prev {int32_t pid;uint64_t user,system;char name[20];};   // pid + 1, 0 free; the name as the pass first saw it
#define CS_PREV 2048
static struct cs_prev *cs_prev;   // allocated with the ring: the kernel's __DATA has no room for it
#define CS_HOT 3
static struct {task_t task;int pid;uint64_t used;char name[20];} cs_hot[CS_HOT];
// The name the CPU time pass first saw for pid (a process that exited before the export has none there).
const char *boot_ptime_name(int pid) {
 if(!cs_prev)return NULL;
 for(unsigned k=0;k<CS_PREV;++k) {
  const struct cs_prev *at=&cs_prev[((unsigned)pid+k)%CS_PREV];
  if(at->pid==pid+1)return at->name[0]?at->name:NULL;
  if(!at->pid)return NULL;
 }
 return NULL;
}
static uint64_t cs_ptime_now;
static uint32_t cs_us(uint64_t mach) {uint64_t ns=0;absolutetime_to_nanoseconds(mach,&ns);return (uint32_t)(ns/1000>UINT32_MAX?UINT32_MAX:ns/1000);}
static int cs_ptime_one(proc_t p,void *arg) {
 (void)arg;
 task_t task=proc_task(p);
 if(!task || !cs_prev)return 0;
 const int pid=proc_pid(p);
 const struct recount_times_mach t=recount_task_times(task);
 // The pid's slot, open addressing; a full table records nothing new.
 struct cs_prev *slot=NULL;
 for(unsigned k=0;k<CS_PREV;++k) {
  struct cs_prev *at=&cs_prev[((unsigned)pid+k)%CS_PREV];
  if(at->pid==pid+1 || !at->pid){slot=at;break;}
 }
 if(!slot)return 0;
 const bool known=slot->pid==pid+1;
 const uint64_t user=t.rtm_user,system=t.rtm_system;
 // A pid used again starts from zero.
 const uint64_t du=user>=slot->user?user-slot->user:user,ds=system>=slot->system?system-slot->system:system;
 slot->pid=pid+1;slot->user=user;slot->system=system;
 if(!known || !strcmp(slot->name,"xpcproxy")) {
  strlcpy(slot->name,proc_best_name(p),sizeof(slot->name));uint64_t words[4]={0};memcpy(words,slot->name,sizeof slot->name);
  boot_latency_record(14,(uintptr_t)proc_task(p),(uint32_t)pid,words[0],words[1],words[2],words[3]);
 }
 if(!known || (!du && !ds) || !boot_ptime_ring)return 0;
 // The pass's three busiest processes, for their busiest thread's stack (cs_hot_samples).
 const uint64_t used=du+ds;
 for(unsigned k=0;k<CS_HOT;++k) {
  if(cs_hot[k].task && cs_hot[k].used>=used)continue;
  if(cs_hot[CS_HOT-1].task)task_deallocate(cs_hot[CS_HOT-1].task);
  for(unsigned m=CS_HOT-1;m>k;--m)cs_hot[m]=cs_hot[m-1];
  task_reference(task);cs_hot[k].task=task;cs_hot[k].pid=pid;cs_hot[k].used=used;strlcpy(cs_hot[k].name,slot->name,sizeof(cs_hot[k].name));
  break;
 }
 struct cs_ptime r;memset(&r,0,sizeof(r));
 r.abs=cs_ptime_now;r.pid=pid;r.user_us=cs_us(du);r.system_us=cs_us(ds);r.priority=(int16_t)task->priority;
 const uint32_t n=boot_ptime_count;boot_ptime_ring[n&(CS_PTIME_RING-1)]=r;boot_ptime_count=n+1;
 return 0;   // PROC_RETURNED
}
// Stuck threads: a thread that has sat in the same kernel-side wait, without a context switch, for 20 s or more. Counted are an
// uninterruptible wait of a user process's thread (a busy page, a lock, I/O) and, in any thread, a wait for a VM object or page even
// when it is interruptible: a page fault waits for a busy page that way, and so may the thread that holds another page busy. Such a
// wait that never ends is a kernel deadlock, and the process just stops without a word (macOS: loginwindow in the 4K shared region
// pager; vm_object_upl_request and vm_object_copy_delayed, run53 to run61). The scan covers the live processes, the kernel's own
// threads (VM waits only: most of them idle in an uninterruptible wait) and the tasks that are terminated but not gone: a process
// killed while one of its threads sits in such a wait leaves the process list, and the thread still holds what it held.
// Rows, per thread (n counts the threads shown):
//  SKn p<pid> <name> tid=<id> <seconds>s hint=<block hint> ev=<wait event> st=<thread state: 1 waiting, 8 uninterruptible> [dead]
//      name: the process's, a kernel thread's own; dead: the task is terminated.
//  SKn k <kernel return addresses 1 to 6, unslid>
//  SKn f, SKn g, SKn h <the return addresses that follow, up to 24 in all>: eight digits stand for an address with the upper half
//      of the first address on row k.
//  SKn o <object> [file=<name> | vp=<vnode>] [sh=<shadow levels down to that file>] pip=<paging_in_progress>
//      aip=<activity_in_progress> [pg=<offset of the busy page> pf=<page flags>] res=<resident pages> fl=<object flags>
//      The VM object a thread with a VM block hint waits for: hint 0x16 the object of the busy page, 0x17 to 0x1d the object whose
//      event it is. pf: 1 busy, 2 absent, 4 cleaning, 8 laundry, 10 free when done, 20 wanted, 40 overwriting, 80 dirty, 100 error,
//      bits 12 to 15 the queue state (vm_page_q_state_t). fl: 1 internal, 2 pager ready, 4 pager created, 8 true share, 10 alive,
//      20 code signed, 40 has wired pages, 80 page list request in progress, 100 has a shadow, 200 has a copy object,
//      400 terminating, 800 the shared cache, bits 12 to 15 the copy strategy.
// The first row adds the external pageout queue: a file page queued there holds an activity reference on its object until the
// pageout thread takes it. A kernel without VM block hints (BT_STUCK_VM 0) has neither the VM waits nor the object rows.
// boot_stuck_scan(seconds) is called once per log round.
#define BT_STUCK 6
#define BT_STUCK_SEEN 512
#define BT_STUCK_PROBE 8
#define BT_STUCK_FRAMES 24
struct bt_stuck {int pid;char name[20];uint64_t tid,event,kernel[BT_STUCK_FRAMES];unsigned hint,seconds,state,kind;
                 uint64_t object,vnode,offset;uint32_t activity,resident;uint16_t paging,oflags,page;uint8_t have,depth;char file[36];};
static struct bt_stuck *stuck_draft,*stuck_published;   // allocated at the first scan: the kernel's __DATA has no room for them
static unsigned stuck_draft_count,stuck_published_count,stuck_clock,stuck_total;
static struct {uint64_t tid,event;uint32_t switches;uint16_t since,seen;} stuck_seen[BT_STUCK_SEEN];
#if BT_STUCK_VM
static bool stuck_vm_hint(unsigned hint) {return hint==kThreadWaitPageBusy || (hint>=kThreadWaitPLReqInProgress && hint<=kThreadWaitPageInThrottle);}
#else
static bool stuck_vm_hint(unsigned hint) {(void)hint;return false;}
#endif
// The seconds a thread has been seen in this wait with no context switch. Thread ids hash with linear probing, and an entry no scan
// has refreshed for 15 s is free again (its thread left the wait or ended), so two waiting threads with the same hash each keep one.
static unsigned stuck_age(uint64_t tid,uint64_t event,uint32_t switches) {
 const uint16_t now=(uint16_t)stuck_clock;
 __typeof__(stuck_seen[0]) *seen=NULL,*spare=NULL;
 for(unsigned probe=0;probe<BT_STUCK_PROBE;++probe) {
  __typeof__(stuck_seen[0]) *slot=&stuck_seen[(tid+probe)&(BT_STUCK_SEEN-1)];
  if(slot->tid==tid) {seen=slot;break;}
  if(!spare && (!slot->tid || (uint16_t)(now-slot->seen)>=15))spare=slot;
 }
 if(seen && seen->event==event && seen->switches==switches) {seen->seen=now;return (uint16_t)(now-seen->since);}
 if(!seen)seen=spare;
 if(seen) {seen->tid=tid;seen->event=event;seen->switches=switches;seen->since=now;seen->seen=now;}
 return 0;
}
// A row for the next stuck thread; when all are taken, a thread in a VM wait replaces one that is not.
static struct bt_stuck *stuck_slot(bool vm) {
 if(stuck_draft_count<BT_STUCK)return &stuck_draft[stuck_draft_count++];
 if(vm)for(unsigned i=BT_STUCK;i-->0;)if(!stuck_vm_hint(stuck_draft[i].hint))return &stuck_draft[i];
 return NULL;
}
// The object, and for a busy page the page, that a thread in a VM wait waits for. The caller holds the thread's lock with the
// thread still in that wait: the thread references the object it sleeps on and cannot run, so the object stays. Every structure is
// nevertheless copied through ml_nofault_copy (a pointer that is not what it should be ends the read, it cannot fault), no lock is
// taken, and the values are one unsynchronized look. An internal object's file is that of the first file object in its shadow chain.
#if BT_STUCK_VM
static void stuck_vm_object(struct bt_stuck *r) {
 vm_offset_t object=0;
 if(r->hint==kThreadWaitPageBusy) {
  struct vm_page page;
  if(ml_nofault_copy((vm_offset_t)r->event,(vm_offset_t)&page,sizeof(page))!=sizeof(page))return;
  object=(vm_offset_t)VM_PAGE_OBJECT(&page);r->offset=page.vmp_offset;r->have|=2;
  r->page=(uint16_t)((page.vmp_busy?1U:0)|(page.vmp_absent?2U:0)|(page.vmp_cleaning?4U:0)|(page.vmp_laundry?8U:0)|(page.vmp_free_when_done?0x10U:0)|
                     (page.vmp_wanted?0x20U:0)|(page.vmp_overwriting?0x40U:0)|(page.vmp_dirty?0x80U:0)|(page.vmp_error?0x100U:0)|(((unsigned)page.vmp_q_state&15U)<<12));
 } else object=(vm_offset_t)r->event-(r->hint-kThreadWaitPLReqInProgress);
 struct vm_object copy;
 if(!object || ml_nofault_copy(object,(vm_offset_t)&copy,sizeof(copy))!=sizeof(copy))return;
 r->object=object;r->have|=1;
 r->paging=copy.paging_in_progress;r->activity=copy.activity_in_progress;r->resident=copy.resident_page_count;
 r->oflags=(uint16_t)((copy.internal?1U:0)|(copy.pager_ready?2U:0)|(copy.pager_created?4U:0)|(copy.true_share?8U:0)|(copy.alive?0x10U:0)|
                      (copy.code_signed?0x20U:0)|(copy.wired_page_count?0x40U:0)|(copy.vmo_pl_req_in_progress?0x80U:0)|(copy.shadow?0x100U:0)|
                      (copy.vo_copy?0x200U:0)|(copy.terminating?0x400U:0)|(copy.object_is_shared_cache?0x800U:0)|(((unsigned)copy.copy_strategy&15U)<<12));
 for(unsigned depth=0;depth<4;++depth) {
  if(!copy.internal) {
   memory_object_t pager=copy.pager;
   if(pager && ml_validate_nofault((vm_offset_t)pager,sizeof(*pager)+2*sizeof(void *)) && memory_object_is_vnode_pager(pager)) {
    struct vnode *vp=vnode_pager_lookup_vnode(pager);
    r->vnode=(uint64_t)(uintptr_t)vp;r->depth=(uint8_t)depth;
#ifdef VNODE_PAGER_PEEK_NAME
    if(vp)vnode_pager_peek_name(vp,r->file,sizeof(r->file));
    for(char *c=r->file;*c;++c)if(*c<0x21 || *c>0x7e)*c='?';
#endif
   }
   return;
  }
  const vm_offset_t shadow=(vm_offset_t)copy.shadow;
  if(!shadow || ml_nofault_copy(shadow,(vm_offset_t)&copy,sizeof(copy))!=sizeof(copy))return;
 }
}
#else
static void stuck_vm_object(struct bt_stuck *r) {(void)r;}
#endif
// kind: 0 a live process, 1 the kernel's task, 2 a terminated task.
static void stuck_task(task_t task,int pid,const char *name,unsigned kind) {
 if(!task_lock_try(task))return;
 const unsigned limit=kind==1?2000:96;unsigned visited=0;thread_t thread;
 queue_iterate(&task->threads,thread,thread_t,task_threads) {
  if(++visited>limit)break;
  // Of the kernel's threads only those in a VM wait are locked; the state is read again under the lock.
  if(kind==1 && !stuck_vm_hint((unsigned)thread->block_hint))continue;
  bool irq=ml_set_interrupts_enabled(false);
  if(!simple_lock_try(&thread->sched_lock,&thread_lck_grp)){ml_set_interrupts_enabled(irq);continue;}
  const unsigned state=(unsigned)thread->state,hint=(unsigned)thread->block_hint;const bool vm=stuck_vm_hint(hint);
  if((state&(TH_WAIT|TH_RUN))==TH_WAIT && (vm || (kind!=1 && (state&TH_UNINT)))) {
   const uint64_t tid=thread->thread_id,event=(uint64_t)thread->wait_event;
   const unsigned age=stuck_age(tid,event,thread->c_switch);
   if(age>=20) {
    ++stuck_total;
    struct bt_stuck *r=stuck_slot(vm);
    if(r) {
     memset(r,0,sizeof(*r));
     r->pid=pid;r->tid=tid;r->event=event;r->hint=hint;r->seconds=age;r->state=state;r->kind=kind;
     // thread_get_thread_name writes up to MAXTHREADNAMESIZE (64) bytes.
     char full[64];full[0]=0;
     if(kind==1){thread_get_thread_name(thread,full);full[sizeof(full)-1]=0;}
     strlcpy(r->name,full[0]?full:name,sizeof(r->name));
     bt_kernel_stack_n(thread,r->kernel,BT_STUCK_FRAMES);
     if(vm)stuck_vm_object(r);
    }
   }
  }
  thread_unlock(thread);ml_set_interrupts_enabled(irq);
 }
 task_unlock(task);
}
static int stuck_one(proc_t p,void *arg) {
 (void)arg;
 task_t task=proc_task(p);
 if(task && task!=kernel_task)stuck_task(task,proc_pid(p),proc_best_name(p),0);
 return 0;   // PROC_RETURNED
}
void boot_stuck_scan(unsigned seconds) {
 static unsigned last;
 if(seconds<last+5)return;
 if(!stuck_draft) {
  struct bt_stuck *both=(struct bt_stuck *)IOMallocAligned(2*BT_STUCK*sizeof(struct bt_stuck),4096);
  if(!both)return;
  memset(both,0,2*BT_STUCK*sizeof(struct bt_stuck));stuck_published=both+BT_STUCK;stuck_draft=both;
 }
 last=seconds;stuck_clock=seconds;stuck_draft_count=0;stuck_total=0;
 proc_iterate((1U<<0)|(1U<<2),stuck_one,NULL,NULL,NULL);
 stuck_task(kernel_task,0,"kernel_task",1);
 // The terminated tasks' queue keeps a task until its last reference goes, and that cannot go while one of its threads waits.
 if(lck_mtx_try_lock(&tasks_threads_lock)) {
  task_t task;unsigned visited=0;
  queue_iterate(&terminated_tasks,task,task_t,tasks) {
   if(++visited>256)break;
   proc_t p=(proc_t)get_bsdtask_info(task);
   stuck_task(task,p?proc_pid(p):-1,p?proc_best_name(p):"?",2);
  }
  lck_mtx_unlock(&tasks_threads_lock);
 }
 memcpy(stuck_published,stuck_draft,BT_STUCK*sizeof(struct bt_stuck));stuck_published_count=stuck_draft_count;
}
#define SK_ADD(...) do{if(at>=0 && at<119){const int w=snprintf(row+at,(size_t)(120-at),__VA_ARGS__);at=w<0?119:at+w;}}while(0)
// Return addresses of a stuck thread from index `from`, as many as the row holds and none past `to`; after the first row an address
// with the upper half of the first address is written short. Returns the index of the first address not written.
static unsigned stuck_frames(char *row,int at,const uint64_t *frames,unsigned from,unsigned to) {
 const uint64_t upper=(uint64_t)VM_KERNEL_UNSLIDE(frames[0])>>32;
 unsigned k=from;
 for(;k<to && frames[k];++k) {
  const uint64_t pc=(uint64_t)VM_KERNEL_UNSLIDE(frames[k]);
  const bool brief=from && (pc>>32)==upper;
  if(at+(brief?9:17)>119)break;
  if(brief)SK_ADD(" %08x",(unsigned)pc);else SK_ADD(" %llx",(unsigned long long)pc);
 }
 return k;
}
unsigned boot_stuck_rows(char rows[][120],unsigned max) {
 unsigned n=0,shown=0;
 if(!max)return 0;
 ++n;   // the first row is written last, with the count of threads the rows had room for
 // Threads in a VM wait first: they carry the object rows.
 for(unsigned pass=0;pass<2;++pass)for(unsigned i=0;i<stuck_published_count;++i) {
  const struct bt_stuck *r=&stuck_published[i];
  if(stuck_vm_hint(r->hint)!=!pass)continue;
  unsigned frames=0;while(frames<BT_STUCK_FRAMES && r->kernel[frames])++frames;
  // The addresses after the sixth: rows f, g and (when few of them can be written short) h, built first to know how many there are.
  char deep[3][120];unsigned deep_rows=0;
  for(unsigned next=6;next<frames && deep_rows<3;++deep_rows) {
   char *row=deep[deep_rows];int at=0;SK_ADD("SK%u %c",shown,"fgh"[deep_rows]);next=stuck_frames(row,at,r->kernel,next,frames);
  }
  if(n+2+deep_rows+(r->have&1)>max)continue;
  char *row=rows[n++];int at=0;
  SK_ADD("SK%u p%d %s tid=%llx %us hint=%u ev=%llx st=%x%s",shown,r->pid,r->name,(unsigned long long)r->tid,r->seconds,r->hint,
         (unsigned long long)VM_KERNEL_UNSLIDE_OR_PERM(r->event),r->state,r->kind==2?" dead":"");
  row=rows[n++];at=0;SK_ADD("SK%u k",shown);stuck_frames(row,at,r->kernel,0,6);
  for(unsigned k=0;k<deep_rows;++k)strlcpy(rows[n++],deep[k],120);
  if(r->have&1) {
   row=rows[n++];at=0;
   SK_ADD("SK%u o %llx",shown,(unsigned long long)VM_KERNEL_UNSLIDE_OR_PERM(r->object));
   if(r->file[0])SK_ADD(" file=%s",r->file);else if(r->vnode)SK_ADD(" vp=%llx",(unsigned long long)VM_KERNEL_UNSLIDE_OR_PERM(r->vnode));
   if(r->depth)SK_ADD(" sh=%u",r->depth);
   SK_ADD(" pip=%u aip=%u",r->paging,r->activity);
   if(r->have&2)SK_ADD(" pg=%llx pf=%x",(unsigned long long)r->offset,r->page);
   SK_ADD(" res=%u fl=%x",r->resident,r->oflags);
  }
  ++shown;
 }
#if BT_STUCK_VM
 snprintf(rows[0],120,"stuck threads now %u (shown %u) | external pageout laundry=%u busy=%u",stuck_total,shown,
          vm_pageout_queue_external.pgo_laundry,(unsigned)vm_pageout_queue_external.pgo_busy);
#else
 snprintf(rows[0],120,"stuck threads now %u (shown %u)",stuck_total,shown);
#endif
 return n;
}
// Busiest kernel threads: CPU time each kernel_task thread used since the last scan, the top BT_KCPU by time, as
// "name(or tid) ms" over the interval. macOS run47: top showed kernel_task at 178 % of a CPU on an idle desktop.
#define BT_KCPU 8
#define BT_KCPU_SEEN 1024
struct bt_kcpu {uint64_t tid,used;char name[28];};
static struct bt_kcpu kcpu_published[BT_KCPU];
static unsigned kcpu_published_count,kcpu_interval,kcpu_total_ms;
// The time each thread had at the last scan, hashed by thread id with linear probing. An entry no scan has refreshed since the one
// before the current is free again (its thread ended), so two live threads with the same hash each keep a slot.
#define BT_KCPU_PROBE 16
static struct {uint64_t tid,time;uint32_t scan;} kcpu_seen[BT_KCPU_SEEN];
void boot_kcpu_scan(unsigned seconds) {
 static unsigned last;
 if(seconds<last+10)return;
 const unsigned interval=seconds-last;
 if(!task_lock_try(kernel_task))return;
 static uint32_t scan;
 last=seconds;++scan;
 struct bt_kcpu top[BT_KCPU];memset(top,0,sizeof(top));uint64_t total=0;thread_t thread;unsigned visited=0;
 queue_iterate(&kernel_task->threads,thread,thread_t,task_threads) {
  if(++visited>2000)break;
  const uint64_t tid=thread->thread_id,now=recount_thread_time_mach(thread);
  __typeof__(kcpu_seen[0]) *seen=NULL,*spare=NULL;
  for(unsigned probe=0;probe<BT_KCPU_PROBE;++probe) {
   __typeof__(kcpu_seen[0]) *slot=&kcpu_seen[(tid+probe)&(BT_KCPU_SEEN-1)];
   if(slot->tid==tid) {seen=slot;break;}
   if(!spare && (!slot->tid || (uint32_t)(scan-slot->scan)>1))spare=slot;
  }
  const bool known=seen!=NULL;
  if(!seen)seen=spare;
  if(!seen)continue;
  const uint64_t used=known && now>=seen->time?now-seen->time:0;
  seen->tid=tid;seen->time=now;seen->scan=scan;
  if(!known || !used || (thread->state&TH_IDLE))continue;
  total+=used;
  for(unsigned k=0;k<BT_KCPU;++k) {
   if(top[k].used>=used)continue;
   for(unsigned m=BT_KCPU-1;m>k;--m)top[m]=top[m-1];
   // thread_get_thread_name writes up to MAXTHREADNAMESIZE (64) bytes: into a buffer of that size, then the row's shorter field.
   // (Writing it straight into the 28-byte field overran the stack: "Kernel stack memory corruption detected", macOS run48.)
   char full[64];full[0]=0;thread_get_thread_name(thread,full);full[sizeof(full)-1]=0;
   top[k].tid=tid;top[k].used=used;strlcpy(top[k].name,full,sizeof(top[k].name));
   break;
  }
 }
 task_unlock(kernel_task);
 // recount_thread_time_mach uses the exported Mach timebase.
 for(unsigned k=0;k<BT_KCPU;++k){uint64_t ns=0;absolutetime_to_nanoseconds(top[k].used,&ns);top[k].used=ns/1000000;}
 memcpy(kcpu_published,top,sizeof(kcpu_published));kcpu_published_count=BT_KCPU;kcpu_interval=interval;
 {uint64_t ns=0;absolutetime_to_nanoseconds(total,&ns);kcpu_total_ms=(unsigned)(ns/1000000);}
}
unsigned boot_kcpu_rows(char rows[][120],unsigned max) {
 unsigned n=0;
 if(!kcpu_interval || !max)return 0;
 snprintf(rows[n++],120,"kernel threads: %u ms of CPU in %u s",kcpu_total_ms,kcpu_interval);
 for(unsigned i=0;i<kcpu_published_count && n<max;i+=2) {
  int at=snprintf(rows[n],120,"KC");
  for(unsigned k=i;k<i+2 && k<kcpu_published_count && at>0 && at<100;++k) {
   const struct bt_kcpu *r=&kcpu_published[k];
   if(!r->used)continue;
   if(r->name[0])at+=snprintf(rows[n]+at,120-at," %s %llums",r->name,(unsigned long long)r->used);
   else at+=snprintf(rows[n]+at,120-at," t%llx %llums",(unsigned long long)r->tid,(unsigned long long)r->used);
  }
  ++n;
 }
 return n;
}
static void cs_ptime_pass(void) {
 cs_ptime_now=mach_absolute_time();
 proc_iterate((1U<<0)|(1U<<2),cs_ptime_one,NULL,NULL,NULL);
}
struct cs_rec *boot_client_ring;
volatile uint32_t boot_client_count;
struct cs_target boot_client_targets[32];
volatile unsigned boot_client_target_count;
// The render server and its main client. In backboardd the sampled threads are the Metal frontend's render (1), encode (2) and
// completion (3) threads (NativeGpuThreadTargets); state carries the role in bits 12-13. Other processes are seen through the CPU time pass.
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
static const char *const cs_names[CS_TARGETS]={"WindowServer","Finder"};
#else
static const char *const cs_names[CS_TARGETS]={"backboardd","SpringBoard","Preferences","lsd","iconservicesagent"};
#endif
#define CS_ROLES 3
static task_t cs_task[CS_TARGETS],cs_found_task[CS_TARGETS];
static int cs_pid[CS_TARGETS],cs_found_pid[CS_TARGETS];
// A blocked thread that did not switch since the last record of its slot is not recorded again (at most once a second, as a heartbeat):
// the reader treats a record as lasting until the next one of the same pid.
static uint32_t cs_last_cs[CS_TARGETS][CS_ROLES],cs_last_tick[CS_TARGETS][CS_ROLES],cs_tick;
static uint16_t cs_last_state[CS_TARGETS][CS_ROLES];
static unsigned cs_started;

static int cs_select(proc_t p,void *arg) {
 (void)arg;const char *name=proc_best_name(p);
 for(unsigned i=0;i<CS_TARGETS;++i)if(name && !strcmp(name,cs_names[i]))return 1;
 return 0;
}
static int cs_found(proc_t p,void *arg) {
 (void)arg;const char *name=proc_best_name(p);
 for(unsigned i=0;i<CS_TARGETS;++i) {
  if(!name || strcmp(name,cs_names[i]) || cs_found_task[i])continue;
  task_t task=proc_task(p);
  if(task){task_reference(task);cs_found_task[i]=task;cs_found_pid[i]=proc_pid(p);}
  break;
 }
 return 0;   // PROC_RETURNED
}
// A new target: its shared cache slide and main image address (dyld's all_image_info), for the host's symbolization.
static void cs_note_target(task_t task,int pid,const char *name) {
 const unsigned n=boot_client_target_count;
 for(unsigned i=0;i<n && i<32;++i)if(boot_client_targets[i].pid==pid)return;
 if(n>=32)return;
 struct cs_target *t=&boot_client_targets[n];memset(t,0,sizeof(*t));
 t->pid=pid;t->slide=(unsigned)task->task_shared_region_slide;t->seen=mach_absolute_time();strlcpy(t->name,name,sizeof(t->name));
 vm_map_t map=NULL;
 if(task_lock_try(task)){map=task->map;if(map)vm_map_reference(map);task_unlock(task);}
 if(map) {
  const uint64_t images=task_get_all_image_info_addr(task);
  uint64_t info[2]={0},image[3]={0};
  if(bt_user(images,sizeof(info)) && !read_user(map,images,info,sizeof(info)) && (unsigned)(info[0]>>32) && bt_user(info[1],sizeof(image)) &&
     !read_user(map,info[1],image,sizeof(image)) && bt_user(image[0],32))t->image=image[0];
  vm_map_deallocate(map);
 }
 boot_client_target_count=n+1;
}
static void cs_refresh(void) {
 memset(cs_found_task,0,sizeof(cs_found_task));memset(cs_found_pid,0,sizeof(cs_found_pid));
 proc_iterate((1U<<0)|(1U<<2),cs_found,NULL,cs_select,NULL);
 for(unsigned i=0;i<CS_TARGETS;++i) {
  if(cs_task[i])task_deallocate(cs_task[i]);
  cs_task[i]=cs_found_task[i];cs_pid[i]=cs_found_pid[i];
  if(cs_task[i])cs_note_target(cs_task[i],cs_pid[i],cs_names[i]);
 }
}
extern uint64_t native_gpu_role_thread(uint32_t,uint32_t) __attribute__((weak_import));
// A running target's user registers at the sample instant: the user state saved in its PCB is the one of its last kernel entry, so a
// thread busy in user code showed where it last entered the kernel (its system calls) instead of what it was running. A cross call to the
// CPU it runs on interrupts it there; the handler copies the interrupted user PC, LR and FP when that CPU still runs it in user mode.
// Such samples carry peer -2. One request at a time: the sampler is a single thread, and a request that did not answer within 1 ms stays
// owned by its CPU until it does.
struct cs_ipi {thread_t target;uint64_t pc,lr,fp,abs,tid;uint32_t cpu,pmu[2],pmu_status,switches;bool measure;volatile uint32_t done,user;};
static struct cs_ipi cs_ipi_req;
static volatile bool cs_ipi_busy;
static unsigned cs_exact_enabled = 1, cs_profile;
static uint64_t sb_probe_epoch, sb_probe_total, sb_probe_max;
static unsigned sb_probe_attempts, sb_probe_exact;
static void cs_ipi_handler(void *arg) {
 struct cs_ipi *q=(struct cs_ipi *)arg;
 arm_saved_state_t *s=(arm_saved_state_t *)getCpuDatap()->cpu_int_state;
 if(s && current_thread()==q->target && is_saved_state64(s) && PSR64_IS_USER(get_saved_state_cpsr(s))) {
  q->abs=mach_absolute_time();
  q->cpu=cpu_number();
  if(q->measure){
   q->tid=current_thread()->thread_id;
   q->switches=current_thread()->c_switch;
   q->pmu_status=sb_pmu_read(q->cpu,q->pmu);
  }
  q->pc=(uint64_t)get_saved_state_pc(s);q->lr=(uint64_t)get_saved_state_lr(s);q->fp=(uint64_t)get_saved_state_fp(s);q->user=1;
 }
 __atomic_store_n(&q->done,1,__ATOMIC_RELEASE);
}
// 1: e holds the target's user PC, LR and FP at this instant.
static int cs_exact(thread_t thread,int cpu,struct bt_entry *e,struct cs_rec *sample,bool measure) {
 struct cs_ipi *q=&cs_ipi_req;
 if(cs_ipi_busy) {if(!__atomic_load_n(&q->done,__ATOMIC_ACQUIRE))return 0;cs_ipi_busy=false;}
 if(cpu<0 || cpu==cpu_number())return 0;
 q->target=thread;q->measure=measure;q->user=0;q->pc=q->lr=q->fp=0;__atomic_store_n(&q->done,0,__ATOMIC_RELEASE);
 if(cpu_xcall(cpu,cs_ipi_handler,q)!=KERN_SUCCESS)return 0;
 cs_ipi_busy=true;
 const uint64_t start=mach_absolute_time();uint64_t limit=0;nanoseconds_to_absolutetime(cs_profile ? 150000 : 1000000,&limit);
 while(!__atomic_load_n(&q->done,__ATOMIC_ACQUIRE))if(mach_absolute_time()-start>limit)return 0;
 cs_ipi_busy=false;
 if(!q->user)return 0;
 e->pc=BT_STRIP_USER_PC(q->pc);e->lr=BT_STRIP_USER_PC(q->lr);e->fp=q->fp;e->trap=0;
 // A thread interrupted in user mode has no wait event. Store its CPU in that
 // slot for exact samples only (CLI1 header flag 1).
 sample->abs=q->abs;
 sample->wait=q->cpu;
 if(measure)boot_latency_pmu(sample->pid,q->tid,q->abs,q->cpu,q->switches,q->pmu_status,q->pmu);
 return 1;
}
// Independent single-producer request. Never reuse a timed-out cross-call
// until its target CPU acknowledges it. The optional full profiler has its
// own request and is never started by the compact monitor.
static int cs_exact_live(thread_t t,int cpu,struct bt_entry *e,struct cs_rec *sample) {
 static struct cs_ipi req;
 static bool busy;
 if(busy && !__atomic_load_n(&req.done,__ATOMIC_ACQUIRE))return 0;
 if(cpu<0 || cpu==cpu_number())return 0;
 req.target=t;req.user=0;req.measure=false;
 __atomic_store_n(&req.done,0,__ATOMIC_RELEASE);
 busy=false;
 if(cpu_xcall(cpu,cs_ipi_handler,&req)!=KERN_SUCCESS)return 0;
 busy=true;
 uint64_t start=mach_absolute_time(),limit=0;
 nanoseconds_to_absolutetime(150000,&limit);
 while(!__atomic_load_n(&req.done,__ATOMIC_ACQUIRE))if(mach_absolute_time()-start>=limit)return 0;
 busy=false;
 if(!req.user)return 0;
 e->pc=BT_STRIP_USER_PC(req.pc);e->lr=BT_STRIP_USER_PC(req.lr);e->fp=req.fp;
 sample->abs=req.abs;sample->wait=req.cpu;
 return 1;
}

// Stage 3C-9. Wake on input, not on every frame or property of a task.
// The live worker sleeps indefinitely at rest. Take a sample BEFORE the
// next offer, then a second sample if the same interval reaches 96 ms.
enum { ER_LIVE_SLOTS=16, ER_LIVE_BYTES=3776 };
struct er_live_row { unsigned length; char data[ER_LIVE_BYTES]; };
static struct er_live_row *er_live_rows;
static uint64_t er_live_touch,er_live_offer;
static unsigned er_active,er_live_on,er_live_lost,er_live_index,er_live_tail;
static unsigned er_live_seq;
static uint64_t er_now_us(void) {
 uint64_t ns=0;
 absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
 return ns/1000;
}
void erhai_live_input(uint64_t);
void erhai_live_submit(uint64_t);
void erhai_live_input(uint64_t ns) {
 if(!__atomic_load_n(&er_live_on,__ATOMIC_ACQUIRE))return;
 __atomic_store_n(&er_live_touch,ns/1000,__ATOMIC_RELEASE);
 if(!__atomic_exchange_n(&er_active,1u,__ATOMIC_ACQ_REL))thread_wakeup((event_t)&er_active);
}
void erhai_live_submit(uint64_t ns) {
 if(!__atomic_load_n(&er_live_on,__ATOMIC_ACQUIRE))return;
 __atomic_store_n(&er_live_offer,ns/1000,__ATOMIC_RELEASE);
}
// The first sample needs a new touch or an offer near finger-up. No
// repeated stacks on a stationary screen or across a long idle interval.
static unsigned er_live_due(uint64_t now,uint64_t input,uint64_t offer,uint64_t start,
                            unsigned attempts) {
 if(!input || !offer || now<input || now<offer || now<start || now-input>350000 ||
    (offer>input && offer-input>75000) || attempts>=2)return 0;
 const uint64_t base=offer>start?offer:start;
 return now-base >= (attempts?96000u:34000u);
}
static uint64_t er_us(uint64_t abs) {
 uint64_t ns=0;
 absolutetime_to_nanoseconds(abs,&ns);
 return ns/1000;
}
struct er_live_main {
 struct er_trace trace;
 uint64_t kernel[6],cpu;
 vm_map_t map;
 ipc_space_t space;
 int state,hint,runq,exact,core;
};
static struct er_live_main er_live_tasks[3];
static char er_tmp_row[ER_ROW];

// Capture all saved states before doing any cross-map reads. The
// scheduler lock guards blocked kernel stack walking, never symbol lookup.
static void er_live_take(unsigned which,struct er_live_main *m) {
 memset(m,0,sizeof(*m));
 int pid=__atomic_load_n(&er_session[which],__ATOMIC_ACQUIRE);
 if(pid<=1)return;
 proc_t p=proc_find(pid);
 if(!p)return;
 const char *name=proc_best_name(p);
 task_t task=name && !strcmp(name,er_session_names[which])?proc_task(p):NULL;
 if(task)task_reference(task);
 proc_rele(p);
 if(!task)return;
 struct er_trace *r=&m->trace;
 thread_t running=THREAD_NULL;
 int cpu=-1;
 if(task_lock_try(task)) {
  if(task->active && task->map && !queue_empty(&task->threads)) {
   thread_t t=(thread_t)queue_first(&task->threads);
   bool irq=ml_set_interrupts_enabled(false);
   if(simple_lock_try(&t->sched_lock,&thread_lck_grp)) {
    r->when=mach_absolute_time();r->pid=pid;r->tid=t->thread_id;r->switches=t->c_switch;
    m->state=t->state;m->hint=t->block_hint;m->runq=thread_get_runq(t)!=PROCESSOR_NULL;
    m->cpu=recount_thread_time_mach(t);
    bt_kernel_stack_n(t,m->kernel,6);
    arm_saved_state_t *ss=t->machine.upcb;
    if(ss && is_saved_state64(ss)) {
     er_registers(r,ss);
     if((t->state&TH_WAIT) && (int32_t)get_saved_state_reg(ss,16)==-47) {
      for(unsigned k=1;k<=5;++k)if(k!=2)r->bt.regs[k]=(uint64_t)get_saved_state_reg(ss,k);
     }
    }
    processor_t on=t->last_processor;
    if((t->state&TH_RUN) && !m->runq && on && on->active_thread==t)cpu=on->cpu_id;
    thread_unlock(t);
   }
   ml_set_interrupts_enabled(irq);
   if(r->pid) {
    if(cpu>=0) {thread_reference(t);running=t;}
    r->slide=task->task_shared_region_slide;
    r->image_info=task_get_all_image_info_addr(task);
    m->map=task->map;vm_map_reference(m->map);
    m->space=task->itk_space;if(m->space)is_reference(m->space);
   }
  }
  task_unlock(task);
 }
 task_deallocate(task);
 if(running) {
  struct cs_rec tmp={0};
  if(cs_exact_live(running,cpu,&r->bt,&tmp)) {r->when=tmp.abs;m->exact=1;m->core=tmp.wait;}
  thread_deallocate(running);
 }
}
static int er_live_emit(unsigned which,unsigned seq,char *dst,unsigned room) {
 struct er_live_main *m=&er_live_tasks[which];
 struct er_trace *r=&m->trace;
 if(!r->pid)return snprintf(dst,room,"[erhai absent] seq=%u role=%u\n",seq,which);
 er_tmp_row[0]=0;
 er_port_info(er_tmp_row,r,m->map,m->space,0);
 if(m->space)is_release(m->space);
 vm_map_deallocate(m->map);
 // Kernel call sites are offsets from a function in this exact link.
 // Do not save kernel data pointers, wait channels or raw kernel slides.
 char k[6*18+1]={0};
 int n=0;
 for(unsigned i=0;i<6 && m->kernel[i];++i) {
  uint64_t off=(m->kernel[i]-(uint64_t)(uintptr_t)&erhai_ui_trace_start)&0xffffffffffffULL;
  n+=snprintf(k+n,sizeof(k)-(unsigned)n,"%s%llx",i?"/":"",off);
 }
 int complete=0;
 for(unsigned j=0;er_tmp_row[j];++j)if(!strncmp(er_tmp_row+j," frames=",8)) {complete=1;break;}
 if(!complete)return snprintf(dst,room,"[erhai absent] seq=%u role=%u\n",seq,which);
 return snprintf(dst,room,
    "[erhai main] seq=%u role=%u state=%x hint=%d runq=%d exact=%d core=%d us=%llu cpu_us=%llu kernel=%s %s\n",
    seq,which,m->state,m->hint,m->runq,m->exact,m->exact?m->core:-1,er_us(r->when),er_us(m->cpu),k,
    er_tmp_row+sizeof("[erhai ipc] ")-1);
}
extern uint64_t erhai_prime_sample(void);
static void er_take_live(uint64_t offer,uint64_t input,uint64_t baseline,uint64_t *io,unsigned attempt) {
 unsigned seq=++er_live_seq;
 struct er_live_row *slot=er_live_rows+(er_live_index%ER_LIVE_SLOTS);
 if(__atomic_load_n(&slot->length,__ATOMIC_ACQUIRE)) {
  __atomic_fetch_add(&er_live_lost,1u,__ATOMIC_RELAXED);return;
 }
 const uint64_t prime=erhai_prime_sample();
 uint64_t now=er_now_us(),end[6]={0};
 erhai_latency_io(end);
 if(__atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE)!=offer)return;
 for(unsigned i=0;i<3;++i)er_live_take(i,&er_live_tasks[i]);
 unsigned live=__atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE)==offer;
 for(unsigned j=0;j<6;++j)end[j]=end[j]>=io[j]?end[j]-io[j]:0;
 int n=snprintf(slot->data,ER_LIVE_BYTES,
    "[erhai stall] seq=%u offer_us=%llu input_us=%llu at_us=%llu live=%u attempt=%u from_us=%llu "
    "writes=%llu flush=%llu flush_us=%llu ufs_write=%llu sync=%llu sync_us=%llu prime_mhz=%u measured_us=%llu\n",
    seq,offer,input,now,live,attempt,baseline,end[0],end[1],er_us(end[2]),end[3],end[4],er_us(end[5]),
    (unsigned)(prime&65535),prime>>16);
 for(unsigned i=0;i<3;++i) {
  // Always release all three map/space references, even if the slot fills.
  unsigned at=(n>0 && n<ER_LIVE_BYTES)?(unsigned)n:ER_LIVE_BYTES-1;
  int count=er_live_emit(i,seq,slot->data+at,ER_LIVE_BYTES-at);
  if(count<=0 || (unsigned)count>=ER_LIVE_BYTES-at)n=ER_LIVE_BYTES;
  else n+=count;
 }
 if(n>0 && n<ER_LIVE_BYTES) {
  __atomic_store_n(&slot->length,(unsigned)n,__ATOMIC_RELEASE);
  ++er_live_index;
 } else __atomic_fetch_add(&er_live_lost,1u,__ATOMIC_RELAXED);
}
// Compact 24A446 events. Keep PC/LR and a bounded caller chain only.
enum { ER_FATAL_SLOTS=6, ER_FATAL_TEXT=1024 };
struct er_origin {
 uint64_t when,tid,slide,pc,lr,frames[32];
 unsigned walk;
};
static void er_origin_here(struct er_origin *o,unsigned depth) {
 thread_t t=current_thread();
 task_t task=current_task();
 arm_saved_state_t *ss=t->machine.upcb;
 o->tid=t->thread_id;
 if(!ss || !is_saved_state64(ss) || task==kernel_task || !task->map || task->map!=current_map()) {
  o->walk=4;return;
 }
 o->slide=task->task_shared_region_slide;
 o->pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(ss));
 o->lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(ss));
 struct bt_entry e={0};
 e.fp=(uint64_t)get_saved_state_fp(ss);
 if(bt_user(o->pc,4) && depth<=sizeof(o->frames)/sizeof(o->frames[0]))bt_walk_n(&e,read_user,task->map,o->frames,depth);
 else e.error=4;
 o->walk=e.error;
}

static int er_origin_text(char *buf,unsigned cap,const struct er_origin *o) {
 int n=snprintf(buf,cap,"us=%llu tid=%llu slide=%llx pc=%llx lr=%llx walk=%u frames=",
     er_us(o->when),o->tid,o->slide,o->pc,o->lr,o->walk);
 for(unsigned i=0;i<sizeof(o->frames)/sizeof(o->frames[0]) && o->frames[i] && n>0 && (unsigned)n<cap;++i)
  n+=snprintf(buf+n,cap-(unsigned)n,"%s%llx",i?"/":"",o->frames[i]);
 return n;
}
// SIGABRT can reach exit_with_reason with OS_REASON_SIGNAL and no
// description. In the verified 24A446 shared cache, version 7 of these
// __DATA,__crash_info records has the published message pointer at +8.
// Read only that field for a self-exiting platform SpringBoard. No heap
// scan, exception-object traversal, argv or general string collection.
static int er_generic_reason(const char *text) {
 static const char generic[]="terminating due to uncaught exception of type NSException";
 if(!text || strncmp(text,generic,sizeof(generic)-1))return 0;
 text+=sizeof(generic)-1;
 while(*text==' ' || *text=='\r' || *text=='\n')++text;
 return !*text;
}

static const char *er_assertion(void *map,uint64_t slide,bt_reader rd,char *out,unsigned cap) {
 static const uint8_t expected[16]={0xce,0x33,0xb2,0xba,0x2e,0xbb,0x3b,0x58,
                                    0xa0,0x4e,0x19,0x53,0xe1,0x21,0x12,0xae};
 static const struct {uint64_t address;const char *library;} source[]={
  {0x2ce20aaf8ULL,"libc++abi"},{0x1e3f0c0c0ULL,"libobjc"},{0x1e3f26188ULL,"CoreFoundation"},
  {0x1e3f35270ULL,"Foundation"},{0x1e4159080ULL,"libsystem_c"},{0x1e514fb38ULL,"libdispatch"}};
 uint8_t uuid[16];
 if(!map || cap<2 || slide>0x100000000ULL || (slide&4095) ||
    rd(map,0x180000000ULL+slide+88,uuid,sizeof uuid) || memcmp(uuid,expected,sizeof uuid))return NULL;
 const char *fallback=NULL;
 char saved[96];
 --cap; // leave room for a terminator after the truncation sentinel
 for(unsigned i=0;i<sizeof(source)/sizeof(source[0]);++i) {
  uint64_t hdr[2]={0};
  if(rd(map,source[i].address+slide,hdr,sizeof hdr) || hdr[0]!=7 ||
     !bt_user(hdr[1],cap))continue;
  for(unsigned n=0;n<cap;) {
   uint64_t address=hdr[1]+n;
   unsigned count=4096-(unsigned)(address&4095);
   if(count>32)count=32;
   if(count>cap-n)count=cap-n;
   if(rd(map,address,out+n,count))break;
   if(strnlen(out+n,count)<count) {
    if(out[0] && !er_generic_reason(out))return source[i].library;
    if(out[0] && !fallback) {
     fallback=source[i].library;
     size_t len=strnlen(out,sizeof saved-1);
     memcpy(saved,out,len);saved[len]=0;
    }
    break;
   }
   n+=count;
   if(n==cap) {out[cap]=0;return source[i].library;}
  }
 }
 if(fallback) {
  size_t len=strnlen(saved,cap);
  memcpy(out,saved,len);out[len]=0;
  return fallback;
 }
 out[0]=0;return NULL;
}

struct er_fatal {unsigned state;char line[2688],message[ER_FATAL_TEXT+2];};
static struct er_fatal er_fatal_rows[ER_FATAL_SLOTS];
extern void boot_log_erhai_flush(const char *,unsigned);
void boot_log_erhai_exit(int,int,uint32_t,uint64_t,const char *,int);
void boot_log_erhai_exit(int pid,int status,uint32_t ns,uint64_t code,const char *desc,int same) {
 if(!__atomic_load_n(&er_enabled,__ATOMIC_ACQUIRE))return;
 const uint64_t now=mach_absolute_time();
 const int can_walk=same && !ml_at_interrupt_context() && ml_get_interrupts_enabled() && get_preemption_level()==0;
 for(unsigned i=0;i<ER_FATAL_SLOTS;++i) {
  struct er_fatal *item=&er_fatal_rows[i];
  unsigned empty=ER_FREE;
  if(!__atomic_compare_exchange_n(&item->state,&empty,ER_CAPTURE,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))continue;
  struct er_origin o={0};o.when=now;
  if(can_walk)er_origin_here(&o,20);
  else o.walk=5;
  // Encode the description as data so newlines and % cannot create rows.
  // A plain SIGABRT may have no OS_REASON_USER_DESC at all.
  const unsigned present=desc!=NULL;
  const char *annotation=NULL;
  if(can_walk && (status&127)==6 && (!desc || !desc[0] || er_generic_reason(desc)) && o.walk!=4) {
   annotation=er_assertion(current_map(),o.slide,read_user,item->message,sizeof item->message);
   if(annotation && (!desc || !desc[0] || !er_generic_reason(item->message)))desc=item->message;
   else annotation=NULL;
  }
  unsigned bytes=desc?(unsigned)strnlen(desc,ER_FATAL_TEXT+1):0;
  unsigned len=bytes>ER_FATAL_TEXT?ER_FATAL_TEXT:bytes;
  // Budget for 20 full-width return addresses even on a maximal reason.
  const unsigned room=(sizeof item->line-202-145-20*17-4)/2;
  if(len>room)len=room;
  char *row=item->line;
  const unsigned cap=sizeof item->line;
  int n=snprintf(row,cap,"[erhai abort] seq=%u pid=%d status=%d ns=%u code=%llx self=%u desc_present=%u truncated=%u annotation=%s desc=",
     i+1,pid,status,ns,code,(unsigned)(same!=0),present,(unsigned)(bytes>len),annotation?annotation:"-");
  if(n<=0 || (unsigned)n+len*2+2>=cap)return;
  for(unsigned j=0;j<len;++j) {
   unsigned c=(unsigned char)desc[j];
   row[n++]="0123456789abcdef"[c>>4];row[n++]="0123456789abcdef"[c&15];
  }
  row[n++]=' ';
  n+=er_origin_text(row+n,cap-(unsigned)n,&o);
  if(n<=0 || (unsigned)n+2>=cap)return;
  row[n++]='\n';row[n]=0;
  // Immutable copy retained in the normal slots as well as the urgent
  // message stream. Never wait for storage on behalf of an external sender.
  __atomic_store_n(&item->state,ER_PUBLISHED,__ATOMIC_RELEASE);
  if(can_walk)boot_log_erhai_flush(row,(unsigned)n);
  return;
 }
}

// Single BootLog consumer. Fatal rows are immutable after publication.
static int er_fatal_dump(char *buf,unsigned cap) {
 int n=0;
 for(unsigned i=0;i<ER_FATAL_SLOTS;++i) {
  struct er_fatal *item=&er_fatal_rows[i];
  if(__atomic_load_n(&item->state,__ATOMIC_ACQUIRE)!=ER_PUBLISHED)continue;
  unsigned len=(unsigned)strlen(item->line);
  if((unsigned)n+len>=cap)return n;
  memcpy(buf+n,item->line,len);n+=(int)len;
 }
 if((unsigned)n<cap)buf[n]=0;
 return n;
}

// The named main thread can be idle while QuartzCore or Metal workers
// are running. Sweep only stalled interactive offers. Keep the runnable
// threads and sleepers that actually ran in this interval.
enum {ER_BB_LIMIT=128,ER_BB_BATCHES=8};
struct er_bb_thread {
 struct er_origin origin;
 uint64_t cpu,fp;
 unsigned state,runq,switches,hint;
 int core;
 thread_t ref;
};
struct er_bb_batch {
 unsigned ready,serial,attempt,visited,count,omitted,locked,stale,next;
 uint64_t offer,input,at;
 int pid;
 struct er_bb_thread threads[ER_BB_LIMIT];
};
static struct er_bb_batch *er_batches;
static unsigned er_bb_write,er_bb_read,er_bb_lost;
static int er_bb_due(uint64_t now,uint64_t start,uint64_t input,uint64_t offer,unsigned calls) {
 if(!offer || !input || calls>=2 || now<offer || now<start || now<input || now-input>350000 ||
    (offer>input && offer-input>75000))return 0;
 return now-(offer>start?offer:start)>=(calls?120000u:50000u);
}

static void er_bb_capture(uint64_t offer,uint64_t input,uint64_t start,unsigned attempt) {
 if(!er_batches)return;
 struct er_bb_batch *b=&er_batches[er_bb_write%ER_BB_BATCHES];
 if(__atomic_load_n(&b->ready,__ATOMIC_ACQUIRE)) {
  __atomic_fetch_add(&er_bb_lost,1u,__ATOMIC_RELAXED);return;
 }
 int pid=__atomic_load_n(&er_session[1],__ATOMIC_ACQUIRE);
 proc_t p=pid>1?proc_find(pid):NULL;
 const char *name=p?proc_best_name(p):NULL;
 task_t task=name && !strcmp(name,"backboardd")?proc_task(p):NULL;
 if(task)task_reference(task);
 if(p)proc_rele(p);
 b->at=er_now_us();b->pid=pid;b->offer=offer;b->input=input;b->attempt=attempt;
 b->serial=er_bb_write+1;
 b->visited=b->count=b->omitted=b->locked=b->stale=b->next=0;
 uint64_t since=0;
 nanoseconds_to_absolutetime((offer>start?offer:start)*1000,&since);
 vm_map_t map=NULL;
 if(task && task_lock_try(task)) {
  if(task->active && task->map && !queue_empty(&task->threads) &&
     __atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE)==offer) {
   map=task->map;vm_map_reference(map);
   thread_t main=(thread_t)queue_first(&task->threads),t;
   queue_iterate(&task->threads,t,thread_t,task_threads) {
    if(t==main)continue;
    ++b->visited;
    bool irq=ml_set_interrupts_enabled(false);
    if(!simple_lock_try(&t->sched_lock,&thread_lck_grp)) {
     ml_set_interrupts_enabled(irq);++b->locked;continue;
    }
    if((t->state&TH_RUN) || (t->last_run_time && t->last_run_time>=since)) {
     if(b->count==ER_BB_LIMIT)++b->omitted;
     else {
      struct er_bb_thread *w=&b->threads[b->count++];
      memset(w,0,sizeof(*w));
      w->origin.when=mach_absolute_time();w->origin.tid=t->thread_id;
      w->origin.slide=task->task_shared_region_slide;
      w->switches=t->c_switch;w->state=t->state;w->hint=t->block_hint;
      w->runq=thread_get_runq(t)!=PROCESSOR_NULL;
      w->core=-1;w->cpu=recount_thread_time_mach(t);
      arm_saved_state_t *ss=t->machine.upcb;
      if(ss && is_saved_state64(ss)) {
       w->origin.pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(ss));
       w->origin.lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(ss));
       w->fp=(uint64_t)get_saved_state_fp(ss);
      }
      processor_t on=t->last_processor;
      if((t->state&TH_RUN) && !w->runq && on && on->active_thread==t) {
       w->ref=t;w->core=on->cpu_id;thread_reference(t);
      }
     }
    }
    thread_unlock(t);ml_set_interrupts_enabled(irq);
   }
  }
  task_unlock(task);
 }
 if(task)task_deallocate(task);
 if(!map)b->stale=1;
 // No task/scheduler lock while issuing IPIs or walking another map.
 for(unsigned i=0;i<b->count;++i) {
  struct er_bb_thread *w=&b->threads[i];
  if(w->ref) {
   struct cs_rec sample={0};
   struct bt_entry e={0};
   if(cs_exact_live(w->ref,w->core,&e,&sample)) {
    w->origin.pc=e.pc;w->origin.lr=e.lr;w->fp=e.fp;
    w->origin.when=sample.abs;w->core=(int)sample.wait;
   } else w->core=-1;
   thread_deallocate(w->ref);w->ref=THREAD_NULL;
  }
 }
 if(__atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE)!=offer)b->stale=1;
 for(unsigned i=0;i<b->count && map;++i) {
  struct er_bb_thread *w=&b->threads[i];
  struct bt_entry e={0};e.fp=w->fp;
  if(bt_user(w->origin.pc,4))bt_walk_n(&e,read_user,map,w->origin.frames,6);
  else e.error=4;
  w->origin.walk=e.error;w->fp=0;
 }
 if(map)vm_map_deallocate(map);
 __atomic_store_n(&b->ready,1u,__ATOMIC_RELEASE);
 ++er_bb_write;
}

static int er_bb_dump(char *buf,unsigned cap) {
 if(!er_batches || cap<600)return 0;
 if(cap>18000)cap=18000;
 unsigned at=0;
 for(unsigned i=0;i<ER_BB_BATCHES && at+512<cap;++i) {
  struct er_bb_batch *b=&er_batches[er_bb_read%ER_BB_BATCHES];
  if(!__atomic_load_n(&b->ready,__ATOMIC_ACQUIRE))break;
  if(!b->next)at+=(unsigned)snprintf(buf+at,cap-at,
     "[erhai bbg] seq=%u pid=%d offer_us=%llu input_us=%llu at_us=%llu attempt=%u visited=%u count=%u locked=%u omitted=%u stale=%u lost=%u\n",
     b->serial,b->pid,b->offer,b->input,b->at,b->attempt,b->visited,b->count,b->locked,b->omitted,b->stale,
     __atomic_load_n(&er_bb_lost,__ATOMIC_RELAXED));
  while(b->next<b->count && at+512<cap) {
   struct er_bb_thread *w=&b->threads[b->next++];
   at+=(unsigned)snprintf(buf+at,cap-at,
      "[erhai worker] seq=%u pid=%d state=%x hint=%u runq=%u core=%d exact=%d switches=%u cpu_us=%llu ",
      b->serial,b->pid,w->state,w->hint,w->runq,w->core,w->core>=0,w->switches,er_us(w->cpu));
   at+=(unsigned)er_origin_text(buf+at,cap-at,&w->origin);
   buf[at++]='\n';
  }
  if(b->next<b->count)break;
  __atomic_store_n(&b->ready,0u,__ATOMIC_RELEASE);
  ++er_bb_read;
 }
 buf[at]=0;return (int)at;
}

static void er_live_worker(void *unused,wait_result_t result) {
 (void)unused;(void)result;
 thread_set_thread_name(current_thread(),"ErhaiStall");
 for(;;) {
  assert_wait((event_t)&er_active,THREAD_UNINT);
  if(!__atomic_load_n(&er_active,__ATOMIC_ACQUIRE))thread_block(THREAD_CONTINUE_NULL);
  else clear_wait(current_thread(),THREAD_AWAKENED);
  uint64_t start=__atomic_load_n(&er_live_touch,__ATOMIC_ACQUIRE);
  uint64_t prev=0,baseline=0,io[6]={0};
  unsigned attempts=0,bb_calls=0;
  for(;;) {
   uint64_t input=__atomic_load_n(&er_live_touch,__ATOMIC_ACQUIRE);
   uint64_t offer=__atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE);
   uint64_t now=er_now_us();
   if(now>=input && now-input>350000) {
    __atomic_exchange_n(&er_active,0u,__ATOMIC_ACQ_REL);
    if(__atomic_load_n(&er_live_touch,__ATOMIC_ACQUIRE)!=input)
     __atomic_store_n(&er_active,1u,__ATOMIC_RELEASE);
    break;
   }
   if(prev!=offer || !baseline) {
    prev=offer;attempts=0;bb_calls=0;baseline=now;erhai_latency_io(io);
   }
   if(er_live_due(now,input,offer,start,attempts))er_take_live(offer,input,baseline,io,++attempts);
   now=er_now_us();
   if(er_bb_due(now,start,input,offer,bb_calls))er_bb_capture(offer,input,start,++bb_calls);
   now=er_now_us();
   const uint64_t origin=offer>start?offer:start;
   uint64_t target=origin+(attempts?96000u:34000u);
   const uint64_t next_bb=origin+(bb_calls?120000u:50000u);
   if(bb_calls<2 && next_bb>now && (target<=now || next_bb<target))target=next_bb;
   uint32_t wait=target>now && target-now<34000?(uint32_t)(target-now):34000;
   if(__atomic_load_n(&er_live_offer,__ATOMIC_ACQUIRE)!=offer)wait=2000;
   uint64_t deadline=0;
   clock_interval_to_deadline(wait,1000,&deadline);
   if(assert_wait_deadline((event_t)&er_live_rows,THREAD_UNINT,deadline)==THREAD_WAITING)
    thread_block(THREAD_CONTINUE_NULL);
  }
 }
}
static void er_live_start(void) {
 er_live_rows=IOMallocAligned(sizeof(*er_live_rows)*ER_LIVE_SLOTS,64);
 if(!er_live_rows)return;
 memset(er_live_rows,0,sizeof(*er_live_rows)*ER_LIVE_SLOTS);
 er_batches=IOMallocAligned(sizeof(*er_batches)*ER_BB_BATCHES,64);
 if(er_batches)memset(er_batches,0,sizeof(*er_batches)*ER_BB_BATCHES);
 thread_t th=THREAD_NULL;
 if(kernel_thread_start_priority(er_live_worker,NULL,BASEPRI_KERNEL,&th)==KERN_SUCCESS) {
  thread_deallocate(th);
  __atomic_store_n(&er_live_on,1u,__ATOMIC_RELEASE);
 }
}
static int er_live_dump(char *dst,unsigned cap) {
 if(cap<96)return 0;
 unsigned on=__atomic_load_n(&er_live_on,__ATOMIC_ACQUIRE);
 int n=snprintf(dst,cap,"[erhai monitor] active=%u lost=%u\n",on,
     __atomic_load_n(&er_live_lost,__ATOMIC_RELAXED));
 if(on)for(unsigned i=0;i<ER_LIVE_SLOTS;++i) {
  struct er_live_row *r=er_live_rows+(er_live_tail%ER_LIVE_SLOTS);
  unsigned len=__atomic_load_n(&r->length,__ATOMIC_ACQUIRE);
  if(!len || (unsigned)n+len>=cap || n>20992)break;
  memcpy(dst+n,r->data,len);
  n+=(int)len;
  __atomic_store_n(&r->length,0u,__ATOMIC_RELEASE);
  ++er_live_tail;
 }
 dst[n]=0;
 return n;
}

static void cs_sample(unsigned slot,unsigned role) {
 task_t task=cs_task[slot];
 if(!task || !task_lock_try(task))return;
 vm_map_t map=task->active?task->map:NULL;
 if(!map){task_unlock(task);return;}
 vm_map_reference(map);
 ipc_space_t space=task->itk_space;if(space)is_reference(space);
 struct cs_rec r;memset(&r,0,sizeof(r));
 struct bt_entry e;memset(&e,0,sizeof(e));
 bool got=false;int running_cpu=-1;
 thread_t thread=(thread_t)queue_first(&task->threads);
 const bool server=slot==0;
 const uint64_t render=server && &native_gpu_role_thread?native_gpu_role_thread((uint32_t)cs_pid[slot],role):0;
 if(server && role>1 && !render){task_unlock(task);vm_map_deallocate(map);if(space)is_release(space);return;}
 if(render) {
  thread_t candidate;
  queue_iterate(&task->threads,candidate,thread_t,task_threads)if(candidate->thread_id==render){thread=candidate;break;}
  if(role>1 && (queue_end(&task->threads,(queue_entry_t)thread) || thread->thread_id!=render)){task_unlock(task);vm_map_deallocate(map);if(space)is_release(space);return;}
 }
 if(!queue_end(&task->threads,(queue_entry_t)thread)) {
  if(cs_profile && !server)boot_latency_sb_target(thread->thread_id);
  bool irq=ml_set_interrupts_enabled(false);
  if(simple_lock_try(&thread->sched_lock,&thread_lck_grp)) {
   r.state=(uint16_t)thread->state;if(render && thread->thread_id==render)r.state|=(uint16_t)(role<<12);if(thread_get_runq(thread)!=PROCESSOR_NULL)r.state|=0x8000;
   r.pri=(int16_t)thread->sched_pri;r.cs=thread->c_switch;r.wait=(uint64_t)thread->wait_event;r.cpu=recount_thread_time_mach(thread);
   processor_t on=thread->last_processor;
   if((thread->state&TH_RUN) && !(r.state&0x8000) && on && on->active_thread==thread)running_cpu=on->cpu_id;
   arm_saved_state_t *state=thread->machine.upcb;
   if(state && is_saved_state64(state)) {
    e.pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(state));e.lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(state));
    e.fp=(uint64_t)get_saved_state_fp(state);e.trap=(uint64_t)get_saved_state_reg(state,16);
    for(unsigned reg=0;reg<8;++reg)e.regs[reg]=(uint64_t)get_saved_state_reg(state,reg);
    got=true;
   }
   thread_unlock(thread);
  }
  ml_set_interrupts_enabled(irq);
 }
 task_unlock(task);
 r.abs=mach_absolute_time();r.pid=cs_pid[slot];r.peer=-1;
 const bool attempt=cs_exact_enabled && running_cpu>=0 && (!cs_profile || !server);
 const uint64_t probe_start=cs_profile && attempt ? mach_absolute_time() : 0;
 const bool exact=attempt && cs_exact(thread,running_cpu,&e,&r,cs_profile && &sheng_pmu_fixup && sheng_pmu_fixup);
 if(probe_start){
  uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-probe_start,&ns);
  ++sb_probe_attempts;sb_probe_exact+=exact;sb_probe_total+=ns;
  if(ns>sb_probe_max)sb_probe_max=ns;
 }
 if(exact){got=true;r.peer=-2;}
 if(got) {
  r.frames[0]=e.pc;r.frames[1]=e.lr;
  if(bt_user(e.pc,4) && (!e.lr || bt_user(e.lr,4)))bt_walk_n(&e,read_user,map,&r.frames[2],9);
  if(!exact && e.trap==UINT64_MAX-46){lookup_peer(&e,space);r.peer=e.peer;}
 }
 if(space)is_release(space);
 vm_map_deallocate(map);
 const unsigned k=role-1;
 if((r.state&1) && !(r.state&0x8000) && r.cs==cs_last_cs[slot][k] && r.state==cs_last_state[slot][k] && cs_tick-cs_last_tick[slot][k]<250)return;
 cs_last_cs[slot][k]=r.cs;cs_last_state[slot][k]=r.state;cs_last_tick[slot][k]=cs_tick;
 const uint32_t n=boot_client_count;
 boot_client_ring[n&(CS_RING-1)]=r;
 boot_client_count=n+1;
}
// The busiest thread of each of the pass's three busiest processes (CPU time since the thread's last pass), its stack into the client
// ring: state 0x4000 (0x6000 for a kernel stack, pid 0's threads), cpu the thread's CPU time since its last pass (mach units), wait its
// thread id. The process goes into the C rows (cs_note_target) so its frames symbolize.
struct cs_tprev {uint64_t tid,cpu;};
#define CS_TPREV 8192
static struct cs_tprev *cs_tprev;
static uint64_t cs_thread_delta(thread_t thread) {
 const uint64_t tid=thread->thread_id,cpu=recount_thread_time_mach(thread);
 if(!cs_tprev)return 0;
 for(unsigned k=0;k<64;++k) {
  struct cs_tprev *at=&cs_tprev[(unsigned)(tid+k)%CS_TPREV];
  if(at->tid==tid){const uint64_t d=cpu>=at->cpu?cpu-at->cpu:0;at->cpu=cpu;return d;}
  if(!at->tid){at->tid=tid;at->cpu=cpu;return 0;}
 }
 return 0;
}
static void cs_hot_samples(void) {
 for(unsigned h=0;h<CS_HOT;++h) {
  task_t task=cs_hot[h].task;
  if(!task)continue;
  cs_hot[h].task=NULL;
  const int pid=cs_hot[h].pid;
  if(pid>0)cs_note_target(task,pid,cs_hot[h].name);
  struct cs_rec r;memset(&r,0,sizeof(r));
  bool got=false;
  vm_map_t map=NULL;
  struct bt_entry e;memset(&e,0,sizeof(e));
  if(task_lock_try(task)) {
   thread_t best=THREAD_NULL;uint64_t most=0;
   thread_t thread;
   queue_iterate(&task->threads,thread,thread_t,task_threads) {
    const uint64_t d=cs_thread_delta(thread);
    if(d>most){most=d;best=thread;}
   }
   if(best!=THREAD_NULL) {
    r.cpu=most;r.wait=best->thread_id;
    if(pid==0) {
     uint64_t k[BT_KFRAMES];
     bool irq=ml_set_interrupts_enabled(false);
     if(best!=current_thread() && simple_lock_try(&best->sched_lock,&thread_lck_grp)) {
      r.state=(uint16_t)(best->state|0x6000);r.pri=(int16_t)best->sched_pri;r.cs=best->c_switch;
      bt_kernel_stack(best,k);
      for(unsigned i=0;i<10 && i<BT_KFRAMES;++i)r.frames[i]=k[i];
      r.frames[10]=(uint64_t)ptrauth_strip((void *)(uintptr_t)best->continuation,ptrauth_key_function_pointer);   // a kernel thread's work loop
      thread_unlock(best);got=true;
     }
     ml_set_interrupts_enabled(irq);
    } else {
     map=task->active?task->map:NULL;
     if(map)vm_map_reference(map);
     bool irq=ml_set_interrupts_enabled(false);
     if(simple_lock_try(&best->sched_lock,&thread_lck_grp)) {
      r.state=(uint16_t)(best->state|0x4000);r.pri=(int16_t)best->sched_pri;r.cs=best->c_switch;
      arm_saved_state_t *state=best->machine.upcb;
      if(state && is_saved_state64(state)) {
       e.pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(state));e.lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(state));
       e.fp=(uint64_t)get_saved_state_fp(state);got=true;
      }
      thread_unlock(best);
     }
     ml_set_interrupts_enabled(irq);
    }
   }
   task_unlock(task);
  }
  if(got && pid>0 && map) {
   r.frames[0]=e.pc;r.frames[1]=e.lr;
   if(bt_user(e.pc,4) && (!e.lr || bt_user(e.lr,4)))bt_walk_n(&e,read_user,map,&r.frames[2],9);
  }
  if(map)vm_map_deallocate(map);
  task_deallocate(task);
  if(!got || !boot_client_ring)continue;
  r.abs=mach_absolute_time();r.pid=pid;r.peer=-1;
  const uint32_t n=boot_client_count;
  boot_client_ring[n&(CS_RING-1)]=r;
  boot_client_count=n+1;
 }
}
enum {CS_WAITER_CAP=6,CS_WAITER_SEEN=512};
struct cs_waiter {struct bt_entry entry;uint64_t tid,wait,kernel[BT_KFRAMES];unsigned state,switches;};
struct cs_wait_seen {uint64_t tid;unsigned switches,state,tick;};
static struct cs_waiter *cs_wait_draft;
static struct cs_wait_seen *cs_wait_seen;
static int cs_wait_peers[2];static unsigned cs_wait_peer_next;
static void cs_wait_task(task_t task,int pid) {
 if(!cs_wait_draft || !cs_wait_seen){boot_latency_record(31,(uint32_t)pid,0,0,0,0,0);return;}
 if(!task_lock_try(task)){boot_latency_record(31,(uint32_t)pid,0,0,0,1,CS_WAITER_CAP);return;}
 vm_map_t map=task->active?task->map:NULL;
 if(!map){task_unlock(task);return;}
 vm_map_reference(map);ipc_space_t space=task->itk_space;if(space)is_reference(space);
 unsigned count=0,visited=0,omitted=0,busy=0;thread_t thread;
 queue_iterate(&task->threads,thread,thread_t,task_threads) {
  if(++visited>128){++omitted;break;}
  bool irq=ml_set_interrupts_enabled(false);
  if(!simple_lock_try(&thread->sched_lock,&thread_lck_grp)){++busy;ml_set_interrupts_enabled(irq);continue;}
  const uint64_t tid=thread->thread_id;const unsigned state=(unsigned)thread->state;
  const unsigned switches=thread->c_switch;struct cs_wait_seen *seen=&cs_wait_seen[tid&(CS_WAITER_SEEN-1)];
  const bool changed=seen->tid!=tid || seen->switches!=switches || seen->state!=state || cs_tick-seen->tick>=250;
  arm_saved_state_t *saved=thread->machine.upcb;
  if((state&TH_WAIT) && changed && saved && is_saved_state64(saved)) {
   if(count>=CS_WAITER_CAP)++omitted;
   else {
    *seen=(struct cs_wait_seen){tid,switches,state,cs_tick};
    struct cs_waiter *r=&cs_wait_draft[count++];memset(r,0,sizeof(*r));
    r->tid=tid;r->wait=(uint64_t)thread->wait_event;r->state=state|((unsigned)thread->block_hint<<16);r->switches=switches;
    struct bt_entry *e=&r->entry;e->pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(saved));e->lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(saved));
    e->fp=(uint64_t)get_saved_state_fp(saved);e->trap=(uint64_t)get_saved_state_reg(saved,16);
    for(unsigned reg=0;reg<8;++reg)e->regs[reg]=(uint64_t)get_saved_state_reg(saved,reg);
    bt_kernel_stack(thread,r->kernel);
   }
  }
  thread_unlock(thread);ml_set_interrupts_enabled(irq);
 }
 task_unlock(task);
 for(unsigned i=0;i<count;++i) {
  struct cs_waiter *r=&cs_wait_draft[i];struct bt_entry *e=&r->entry;uint64_t frames[12]={e->pc,e->lr};e->peer=-1;
  if(bt_user(e->pc,4) && (!e->lr || bt_user(e->lr,4)))bt_walk_n(e,read_user,map,&frames[2],10);
  if(e->trap==UINT64_MAX-46)lookup_peer(e,space);
  boot_latency_waiter(pid,r->tid,r->state,r->wait,r->switches,e->peer,e->peer_code,e->error,frames,r->kernel);
  if(e->peer>0 && e->peer!=pid) {
   bool known=false;for(unsigned n=0;n<CS_TARGETS;++n)if(cs_pid[n]==e->peer)known=true;
   if(!known && cs_wait_peers[0]!=e->peer && cs_wait_peers[1]!=e->peer)cs_wait_peers[cs_wait_peer_next++&1]=e->peer;
  }
 }
 boot_latency_record(31,(uint32_t)pid,visited,count,omitted,busy,CS_WAITER_CAP);
 if(space)is_release(space);vm_map_deallocate(map);
}
static void cs_waiters(void) {
 for(unsigned i=0;i<CS_TARGETS;++i)if(cs_task[i])cs_wait_task(cs_task[i],cs_pid[i]);
 int peers[2]={cs_wait_peers[0],cs_wait_peers[1]};
 for(unsigned i=0;i<2;++i)if(peers[i]>0) {
  proc_t proc=proc_find(peers[i]);if(!proc)continue;
  task_t task=proc_task(proc);if(task)task_reference(task);proc_rele(proc);if(!task)continue;
  char name[32]={0};proc_name(peers[i],name,sizeof name);cs_note_target(task,peers[i],name);
  cs_wait_task(task,peers[i]);task_deallocate(task);
 }
}
extern void erhai_diag_cpu_tick(void);
static void cs_thread(void *arg,wait_result_t result) {
 (void)arg;(void)result;
 for(unsigned tick=0;;++tick) {
  boot_latency_fault_drain();
  if(cs_profile && tick%250==0){
   uint64_t now=0;absolutetime_to_nanoseconds(mach_absolute_time(),&now);
   if(sb_probe_epoch)boot_latency_record(41,sb_probe_epoch/1000,now/1000,sb_probe_attempts,sb_probe_exact,sb_probe_total,sb_probe_max);
   sb_probe_epoch=now;sb_probe_attempts=sb_probe_exact=0;sb_probe_total=sb_probe_max=0;
  }
  if(tick%25==0){erhai_diag_cpu_tick();cs_refresh();cs_ptime_pass();cs_hot_samples();cs_waiters();}   // every 100 ms: an app's launch shows within that
  cs_tick=tick;
  for(unsigned i=0;i<CS_TARGETS;++i)for(unsigned role=1;role<=(i?1u:CS_ROLES);++role)cs_sample(i,role);
  if(boot_cpu_ring) {
   struct cs_cpu c;memset(&c,0,sizeof(c));c.abs=mach_absolute_time();
   for(int cpu=0;cpu<8;++cpu) {
    processor_t p=cpu_to_processor(cpu);
    if(p==PROCESSOR_NULL)continue;
    c.pri[cpu]=(int16_t)p->current_pri;c.idle[cpu]=p->active_thread==p->idle_thread;c.state[cpu]=(uint8_t)p->state;   // pointers only compared
    if(p->active_thread==current_thread())c.idle[cpu]=2;
   }
   const uint32_t n=boot_cpu_count;boot_cpu_ring[n&(CS_CPU_RING-1)]=c;boot_cpu_count=n+1;
  }
  delay_for_interval(4,NSEC_PER_MSEC);
 }
}
void boot_client_sampler_start(void) {
 if(__atomic_exchange_n(&cs_started,1,__ATOMIC_ACQUIRE))return;
 PE_parse_boot_argn("cs-profile",&cs_profile,sizeof(cs_profile));
 if(cs_profile && &sheng_pmu_fixup)sheng_pmu_fixup=sb_pmu_fixup;
 PE_parse_boot_argn("cs-exact",&cs_exact_enabled,sizeof(cs_exact_enabled));
 struct cs_rec *ring=(struct cs_rec *)IOMallocAligned(sizeof(struct cs_rec)*CS_RING,4096);
 if(!ring)return;
 memset(ring,0,sizeof(struct cs_rec)*CS_RING);
 boot_client_ring=ring;
 struct cs_cpu *cpus=(struct cs_cpu *)IOMallocAligned(sizeof(struct cs_cpu)*CS_CPU_RING,4096);
 if(cpus){memset(cpus,0,sizeof(struct cs_cpu)*CS_CPU_RING);boot_cpu_ring=cpus;}
 struct cs_ptime *times=(struct cs_ptime *)IOMallocAligned(sizeof(struct cs_ptime)*CS_PTIME_RING,4096);
 struct cs_prev *prev=(struct cs_prev *)IOMallocAligned(sizeof(struct cs_prev)*CS_PREV,4096);
 struct cs_tprev *tprev=(struct cs_tprev *)IOMallocAligned(sizeof(struct cs_tprev)*CS_TPREV,4096);
 if(tprev){memset(tprev,0,sizeof(struct cs_tprev)*CS_TPREV);cs_tprev=tprev;}
 if(times && prev){memset(prev,0,sizeof(struct cs_prev)*CS_PREV);cs_prev=prev;memset(times,0,sizeof(struct cs_ptime)*CS_PTIME_RING);boot_ptime_ring=times;}
 cs_wait_draft=(struct cs_waiter *)IOMallocAligned(sizeof(struct cs_waiter)*CS_WAITER_CAP,4096);
 cs_wait_seen=(struct cs_wait_seen *)IOMallocAligned(sizeof(struct cs_wait_seen)*CS_WAITER_SEEN,4096);
 if(cs_wait_seen)memset(cs_wait_seen,0,sizeof(struct cs_wait_seen)*CS_WAITER_SEEN);
 thread_t thread=THREAD_NULL;
 if(kernel_thread_start_priority(cs_thread,NULL,BASEPRI_KERNEL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
}
// The calling thread's user stack and the images its frames lie in, for the GPU allocation trace (BootDiagExport.c, kernel.boalloc.bin):
// frames[0] pc, [1] lr, then the frame-pointer chain; slide: the task's shared cache slide (frames in the shared cache symbolize with it).
// A frame below the shared cache (the GPU plugin, the main binary) lies in an image whose __TEXT starts with its Mach-O header: found by
// scanning down page by page from the frame, named by its UUID, and cached per pid. At most two such images per stack.
struct boot_user_image {uint64_t base;uint8_t uuid[16];};
struct boot_user_stack {uint64_t slide,frames[16];struct boot_user_image images[2];uint32_t count,error;};
_Static_assert(sizeof(struct boot_user_stack)==192,"user stack");
struct us_cached {int pid;uint64_t base,size;uint8_t uuid[16];};
static struct us_cached us_cache[16];
static unsigned us_cache_next,us_cache_flag;
static int us_header(vm_map_t map,uint64_t frame,struct us_cached *out) {
 uint64_t page=frame&~UINT64_C(4095);
 for(unsigned i=0;i<16384 && page>=4096;++i,page-=4096) {
  uint32_t head[8]={0};
  if(read_user(map,page,head,4))return 1;
  if(head[0]!=0xfeedfacfu)continue;
  if(read_user(map,page,head,sizeof(head)))return 1;
  const uint32_t ncmds=head[4],sizeofcmds=head[5];
  uint64_t at=page+32;const uint64_t end=at+(sizeofcmds<65536?sizeofcmds:65536);
  memset(out,0,sizeof(*out));out->base=page;
  for(uint32_t c=0;c<ncmds && c<512 && at+8<=end;++c) {
   uint32_t lc[2]={0};
   if(read_user(map,at,lc,sizeof(lc)) || lc[1]<8)return 1;
   if(lc[0]==0x1b && lc[1]>=24)(void)read_user(map,at+8,out->uuid,16);   // LC_UUID
   if(lc[0]==0x19 && lc[1]>=72) {   // LC_SEGMENT_64: segname, vmaddr, vmsize
    struct {char name[16];uint64_t vmaddr,vmsize;} seg;
    if(!read_user(map,at+8,&seg,sizeof(seg)) && !strncmp(seg.name,"__TEXT",16))out->size=seg.vmsize;
   }
   at+=lc[1];
  }
  return frame-page<out->size?0:2;
 }
 return 3;
}
// Allocation bookkeeping can run under a client lock. Use only the saved
// caller pair here. Full main-thread chains are captured by cs_sample.
void erhai_bo_registers(struct boot_user_stack *);
void erhai_bo_registers(struct boot_user_stack *out) {
 arm_saved_state_t *state=current_thread()->machine.upcb;
 if(!state || !is_saved_state64(state)) {out->error=1;return;}
 out->slide=current_task()->task_shared_region_slide;
 out->frames[0]=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(state));
 out->frames[1]=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(state));
 out->count=out->frames[0]?(out->frames[1]?2:1):0;
}
void boot_user_stack_here(struct boot_user_stack *out) {
 memset(out,0,sizeof(*out));
 thread_t thread=current_thread();task_t task=current_task();
 arm_saved_state_t *state=thread->machine.upcb;
 vm_map_t map=task->map;
 if(!state || !is_saved_state64(state) || !map){out->error=1;return;}
 out->slide=task->task_shared_region_slide;
 struct bt_entry e;memset(&e,0,sizeof(e));
 e.pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(state));e.lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(state));
 e.fp=(uint64_t)get_saved_state_fp(state);
 out->frames[0]=e.pc;out->frames[1]=e.lr;
 bt_walk_n(&e,read_user,map,&out->frames[2],14);
 out->error=e.error;
 while(out->count<16 && out->frames[out->count])++out->count;
 const int pid=proc_selfpid();
 unsigned images=0;
 for(unsigned f=0;f<out->count && images<2;++f) {
  const uint64_t frame=out->frames[f];
  if(frame>=0x180000000ULL && frame<0x300000000ULL)continue;   // SHARED_REGION_BASE_ARM64, + SHARED_REGION_SIZE_ARM64
  struct us_cached hit;memset(&hit,0,sizeof(hit));bool cached=false;
  if(!__atomic_exchange_n(&us_cache_flag,1,__ATOMIC_ACQUIRE)) {
   for(unsigned k=0;k<16;++k)if(us_cache[k].pid==pid && us_cache[k].size && frame>=us_cache[k].base && frame-us_cache[k].base<us_cache[k].size)
    {hit=us_cache[k];cached=true;break;}
   __atomic_store_n(&us_cache_flag,0,__ATOMIC_RELEASE);
  }
  if(!cached) {
   if(us_header(map,frame,&hit))continue;
   hit.pid=pid;
   if(!__atomic_exchange_n(&us_cache_flag,1,__ATOMIC_ACQUIRE)) {
    us_cache[us_cache_next++&15]=hit;
    __atomic_store_n(&us_cache_flag,0,__ATOMIC_RELEASE);
   }
  }
  bool known=false;
  for(unsigned k=0;k<images;++k)if(out->images[k].base==hit.base)known=true;
  if(known)continue;
  out->images[images].base=hit.base;memcpy(out->images[images].uuid,hit.uuid,16);++images;
 }
}

// exit-trace=NAME[,NAME...] (default WindowServer,loginwindow): the user frames of a listed process's exit() call, on the kernel log, with
// the shared cache slide (subtract it, then symbolize against the cache). macOS run37: WindowServer called exit(0) 19 s after it started
// with nothing in its own log that said why. The kernel's exit() calls this (macos-droidvm-k27-parity.patch) before exit1.
void native_exit_trace(int pid,const char *name,int status) {
 static char list[128];static int state;
 if(!state){state=PE_parse_boot_arg_str("exit-trace",list,sizeof(list))?2:1;if(state==1)strlcpy(list,"WindowServer,loginwindow",sizeof(list));}
 if(!name||!*name)return;
 const size_t length=strlen(name);bool listed=false;
 for(const char *at=list;*at;){
  const char *end=strchr(at,',');const size_t n=end?(size_t)(end-at):strlen(at);
  if(n==length && !strncmp(at,name,n)){listed=true;break;}
  if(!end)break;at=end+1;
 }
 if(!listed)return;
 thread_t thread=current_thread();arm_saved_state_t *saved=thread->machine.upcb;
 if(!saved || !is_saved_state64(saved))return;
 struct bt_entry e;memset(&e,0,sizeof(e));
 e.pc=BT_STRIP_USER_PC((uint64_t)get_saved_state_pc(saved));e.lr=BT_STRIP_USER_PC((uint64_t)get_saved_state_lr(saved));
 e.fp=(uint64_t)get_saved_state_fp(saved);
 uint64_t frames[18]={e.pc,e.lr};
 vm_map_t map=current_map();
 bt_walk_n(&e,read_user,map,&frames[2],16);
 const unsigned slide=(unsigned)current_task()->task_shared_region_slide;
 printf("exit-trace: pid %d %s status %d cache+%x frames %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",pid,name,status,slide,
  frames[0],frames[1],frames[2],frames[3],frames[4],frames[5],frames[6],frames[7],frames[8]);
 printf("exit-trace: pid %d more %llx %llx %llx %llx %llx %llx %llx %llx %llx\n",pid,frames[9],frames[10],frames[11],frames[12],frames[13],
  frames[14],frames[15],frames[16],frames[17]);
}
