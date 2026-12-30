/* Link the real C graph; synthetic contexts replace privileged event delivery. */
#include "../kernel/src/core/lock_graph.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static lock_graph_t g;
static uint64_t gen[LOCK_GRAPH_INSTANCES+1];
static unsigned cases, class_count;
#define CHECK(x, why) do { if(!(x)){fprintf(stderr,"REJECT %s line=%d\n",why,__LINE__);exit(1);} }while(0)
#define OK(x) CHECK((x)==LOCK_OK,"unexpected-error")
static uintptr_t addr(unsigned i){return 0x1000u+i*32u;}
static lock_context_t ctx(unsigned cpu){return (lock_context_t){.cpu=cpu,.apic=cpu*3+7,.task=cpu+1,.lifecycle=99};}
static lock_stamp_t stamp(uint64_t ns,unsigned cpu){return (lock_stamp_t){.ns=ns,.cpu=cpu,.epoch=1,.collection=1,.source=2,.valid=true};}
static void reset(unsigned classes,unsigned instances){
 memset(&g,0,sizeof(g));class_count=classes;for(unsigned i=0;i<classes;++i)OK(lock_graph_class(&g,i));
 for(unsigned i=0;i<instances;++i)OK(lock_graph_register(&g,addr(i),i%classes,&gen[i]));
}
static lock_attempt_t begin(unsigned i,lock_context_t c,bool t){lock_attempt_t a;OK(lock_graph_begin(&g,addr(i),gen[i],(i)%class_count,&c,0xabc,t,&a));return a;}
static void acquire(unsigned i,lock_context_t c){lock_attempt_t a=begin(i,c,false);OK(lock_graph_acquired(&g,a,&c,true,false,stamp(10,c.cpu),stamp(20,c.cpu)));}
static void release(unsigned i,lock_context_t c){unsigned e;OK(lock_graph_release_prepare(&g,addr(i),gen[i],&c,&e));OK(lock_graph_release_sample(&g,c.cpu,e,stamp(40,c.cpu)));lock_graph_release_finish(&g,c.cpu,e);}
static void learn(unsigned a,unsigned b,lock_context_t c){acquire(a,c);acquire(b,c);release(b,c);release(a,c);}
static void order(void){
 lock_context_t c=ctx(0);lock_attempt_t a;
 reset(4,4);learn(0,1,c);learn(1,2,ctx(1));learn(2,3,ctx(2));acquire(3,c);
 CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&c,0,false,&a)==LOCK_CYCLE,"transitive-cycle");CHECK(g.failure.from==3&&g.failure.to==0&&g.failure.address==addr(0)&&g.failure.generation==gen[0],"first-edge");++cases;
 reset(1,3);acquire(0,c);acquire(1,c);release(0,c);CHECK(g.count[0]==1&&g.held[0][0].generation==gen[1],"non-lifo");release(1,c);++cases;
 reset(1,2);acquire(1,c);CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&c,0,false,&a)==LOCK_INSTANCE_ORDER,"same-class-order");++cases;
 reset(1,2);acquire(1,c);a=begin(0,c,true);CHECK(lock_graph_acquired(&g,a,&c,true,false,stamp(10,0),stamp(20,0))==LOCK_INSTANCE_ORDER,"same-class-try-order");++cases;
 reset(1,1);acquire(0,c);CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&c,0,false,&a)==LOCK_RECURSIVE,"same-instance");++cases;
}
/* Independent topological elimination, no shared incremental closure. */
static bool cyclic(unsigned mask){
 unsigned alive=15;
 for(unsigned iteration=0;iteration<4;++iteration){bool removed=false;
  for(unsigned b=0;b<4;++b)if(alive&(1u<<b)){bool incoming=false;unsigned bit=0;
   for(unsigned a=0;a<4;++a)for(unsigned d=0;d<4;++d)if(a!=d){if(d==b&&(alive&(1u<<a))&&(mask&(1u<<bit)))incoming=true;++bit;}
   if(!incoming){alive&=~(1u<<b);removed=true;}}
  if(!removed)break;
 }return alive!=0;
}
static void graphs(void){lock_context_t c=ctx(0);
 for(unsigned mask=0;mask<4096;++mask){reset(4,4);unsigned bit=0,prefix=0;bool rejected=false;
  for(unsigned a=0;a<4&&!rejected;++a)for(unsigned b=0;b<4;++b)if(a!=b){unsigned eb=1u<<bit++;if(!(mask&eb))continue;
   prefix|=eb;acquire(a,c);lock_attempt_t at;lock_error_t e=lock_graph_begin(&g,addr(b),gen[b],(b)%class_count,&c,0,false,&at);
   CHECK((e==LOCK_CYCLE)==cyclic(prefix),"independent-graph-oracle");if(e){rejected=true;break;}
   OK(lock_graph_acquired(&g,at,&c,true,false,stamp(10,0),stamp(20,0)));release(b,c);release(a,c);}
  CHECK(rejected==cyclic(mask),"complete-graph-oracle");}++cases;
}
static void irq_usage(void){lock_context_t t=ctx(0),q=ctx(1);t.enabled=true;q.irq=true;q.depth=1;q.interrupt=1;lock_attempt_t a;
 reset(3,3);acquire(0,t);release(0,t);CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&q,0,false,&a)==LOCK_IRQ_CONFLICT,"unsafe-then-irq");++cases;
 reset(3,3);acquire(0,q);release(0,q);CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&t,0,false,&a)==LOCK_IRQ_CONFLICT,"irq-then-unsafe");++cases;
 reset(3,3);learn(0,1,ctx(0));learn(1,2,ctx(0));acquire(2,t);release(2,t);CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&q,0,false,&a)==LOCK_IRQ_CONFLICT,"late-transitive-irq");++cases;
 reset(3,3);learn(0,1,ctx(0));learn(1,2,ctx(0));acquire(0,q);release(0,q);CHECK(lock_graph_begin(&g,addr(2),gen[2],(2)%class_count,&t,0,false,&a)==LOCK_IRQ_CONFLICT,"late-transitive-enable");++cases;
 reset(1,1);acquire(0,t);release(0,t);a=begin(0,q,true);OK(lock_graph_acquired(&g,a,&q,true,false,stamp(10,1),stamp(20,1)));release(0,q);CHECK(g.irq_classes==0,"irq-try-no-blocking-usage");++cases;
 reset(1,1);a=begin(0,q,true);OK(lock_graph_acquired(&g,a,&q,true,false,stamp(10,1),stamp(20,1)));release(0,q);acquire(0,t);release(0,t);CHECK(g.irq_classes==0,"irq-try-reverse-discovery");++cases;
 reset(1,1);acquire(0,q);release(0,q);acquire(0,ctx(0));CHECK(lock_graph_enable_irqs(&g,&t)==LOCK_IRQ_CONFLICT,"enable-held-irq-class");++cases;
}
static void lifetime(void){lock_context_t c=ctx(0);lock_attempt_t a;unsigned e;uint64_t next;
 reset(1,1);acquire(0,c);CHECK(lock_graph_register(&g,addr(0),0,&next)==LOCK_LIVE_INSTANCE,"reinit-live");++cases;
 reset(1,1);a=begin(0,c,false);CHECK(lock_graph_retire(&g,addr(0),gen[0])==LOCK_LIVE_INSTANCE,"destroy-pending");++cases;
 reset(1,1);acquire(0,c);CHECK(lock_graph_retire_range(&g,addr(0),32)==LOCK_LIVE_INSTANCE,"free-live-range");++cases;
 reset(1,1);uint64_t old=gen[0];OK(lock_graph_retire(&g,addr(0),old));OK(lock_graph_register(&g,addr(0),0,&gen[0]));CHECK(gen[0]!=old&&lock_graph_begin(&g,addr(0),old,(0)%class_count,&c,0,false,&a)==LOCK_STALE,"stale-generation");++cases;
 reset(1,1);acquire(0,c);release(0,c);CHECK(lock_graph_release_prepare(&g,addr(0),gen[0],&c,&e)==LOCK_NOT_OWNED,"double-unlock");++cases;
 reset(1,1);acquire(0,c);lock_context_t other=ctx(1);CHECK(lock_graph_release_prepare(&g,addr(0),gen[0],&other,&e)==LOCK_NOT_OWNED,"wrong-owner");++cases;
 reset(1,1);acquire(0,c);a=begin(0,c,true);OK(lock_graph_acquired(&g,a,&c,false,false,stamp(0,0),stamp(0,0)));CHECK(g.count[0]==1&&g.statistics[0].try_failed==1&&g.statistics[0].acquired==1,"failed-try-owner");release(0,c);++cases;
}
static void interrupted_try(void){
 for(unsigned succeeds=0;succeeds<2;++succeeds){
  reset(1,1);lock_context_t task=ctx(0),irq=ctx(0);task.enabled=true;
  irq.irq=true;irq.depth=1;irq.vector=34;irq.interrupt=91;
  /* An IRQ can acquire a free lock before the interrupted try reaches CAS. */
  lock_attempt_t outer=begin(0,task,true),inner=begin(0,irq,true);
  OK(lock_graph_acquired(&g,inner,&irq,true,false,stamp(10,0),stamp(20,0)));
  unsigned entry;
  CHECK(lock_graph_release_prepare(&g,addr(0),gen[0],&irq,&entry)==LOCK_OK,"interrupt-try-release-owner");
  OK(lock_graph_release_sample(&g,0,entry,stamp(40,0)));lock_graph_release_finish(&g,0,entry);
  CHECK(g.count[0]==1&&g.held[0][0].sequence==outer.token&&g.held[0][0].state==LOCK_ATTEMPT,"interrupt-try-pending-preserved");
  OK(lock_graph_acquired(&g,outer,&task,succeeds!=0,false,stamp(50,0),stamp(60,0)));
  if(succeeds)release(0,task);
  CHECK(!g.count[0]&&g.statistics[0].attempts==2&&g.statistics[0].acquired==1+succeeds&&
        g.statistics[0].released==1+succeeds&&g.statistics[0].try_failed==1-succeeds,"interrupt-try-population");
  ++cases;
 }
}
static void transfer(void){lock_context_t c=ctx(0);
 reset(1,1);acquire(0,c);OK(lock_graph_transfer_begin(&g,addr(0),&c,42));OK(lock_graph_transfer_finish(&g,addr(0),&c,42,2,9));c.task=2;c.lifecycle=9;release(0,c);
 CHECK(g.statistics[0].acquired==1&&g.statistics[0].released==1&&g.count[0]==0,"single-transfer");++cases;
 for(unsigned w=0;w<4;++w){c=ctx(0);reset(2,2);acquire(0,c);OK(lock_graph_transfer_begin(&g,addr(0),&c,42));
  if(w==0)c.cpu=1;
  if(w==1)c.apic++;
  if(w==2)c.task++;
  CHECK(lock_graph_transfer_finish(&g,addr(0),&c,w==3?43:42,2,9)==LOCK_BAD_TRANSFER,"invalid-transfer");++cases;}
 c=ctx(0);reset(2,2);acquire(0,c);acquire(1,c);CHECK(lock_graph_transfer_begin(&g,addr(0),&c,42)==LOCK_BAD_TRANSFER,"external-transfer-reference");++cases;
}
static void statistics(void){static lock_statistics_t out[LOCK_GRAPH_CLASSES];uint64_t seq,pending,owned;lock_context_t c=ctx(0);
 reset(1,1);lock_attempt_t a=begin(0,c,false);OK(lock_graph_snapshot(&g,out,LOCK_GRAPH_CLASSES,&seq,&pending,&owned));CHECK(seq==1&&pending==1&&owned==0&&out[0].pending==1&&out[0].owned==0&&out[0].attempts==1,"snapshot-pending");
 OK(lock_graph_acquired(&g,a,&c,true,true,stamp(10,0),stamp(20,0)));release(0,c);a=begin(0,c,true);OK(lock_graph_acquired(&g,a,&c,false,false,stamp(0,0),stamp(0,0)));
 OK(lock_graph_snapshot(&g,out,LOCK_GRAPH_CLASSES,&seq,&pending,&owned));CHECK(seq==2&&!pending&&!owned&&out[0].attempts==2&&out[0].acquired==1&&out[0].released==1&&out[0].contended==1&&out[0].try_failed==1&&out[0].wait_total==10&&out[0].wait_max==10&&out[0].hold_max==20&&out[0].wait_valid==1&&out[0].hold_valid==1,"statistics-population");++cases;
 for(unsigned v=0;v<5;++v){reset(1,1);a=begin(0,c,false);lock_stamp_t b=stamp(20,0);
  if(v==0)b.epoch++;
  if(v==1)b.source++;
  if(v==2)b.cpu++;
  if(v==3)b.ns=9;
  if(v==4)b.valid=false;
  OK(lock_graph_acquired(&g,a,&c,true,false,stamp(10,0),b));CHECK(g.statistics[0].wait_valid==0&&(v==4?g.statistics[0].wait_unavailable:g.statistics[0].wait_invalid)==1,"invalid-timestamp");++cases;}
 reset(1,1);a=begin(0,c,false);OK(lock_graph_acquired(&g,a,&c,true,false,stamp(10,1),stamp(20,1)));CHECK(g.statistics[0].wait_invalid==1&&g.statistics[0].wait_valid==0,"wrong-clock-cpu");++cases;
 reset(2,1);CHECK(lock_graph_begin(&g,addr(0),gen[0],1,&c,0,false,&a)==LOCK_STALE,"false-class-annotation");++cases;
 reset(1,1);g.statistics[0].attempts=UINT64_MAX;CHECK(lock_graph_begin(&g,addr(0),gen[0],(0)%class_count,&c,0,false,&a)==LOCK_COUNTER_OVERFLOW,"counter-overflow");++cases;
 reset(1,1);g.statistics[0].wait_total=UINT64_MAX;a=begin(0,c,false);CHECK(lock_graph_acquired(&g,a,&c,true,false,stamp(10,0),stamp(20,0))==LOCK_COUNTER_OVERFLOW,"sum-overflow");++cases;
}
static void capacity(void){lock_context_t c=ctx(0);lock_attempt_t a;uint64_t next;
 reset(1,0);CHECK(lock_graph_class(&g,LOCK_GRAPH_CLASSES)==LOCK_CLASS_CAPACITY,"class-capacity");++cases;
 reset(1,LOCK_GRAPH_INSTANCES);CHECK(lock_graph_register(&g,addr(LOCK_GRAPH_INSTANCES),0,&next)==LOCK_INSTANCE_CAPACITY,"instance-capacity");++cases;
 reset(1,LOCK_GRAPH_DEPTH+1);for(unsigned i=0;i<LOCK_GRAPH_DEPTH;++i)acquire(i,c);CHECK(lock_graph_begin(&g,addr(LOCK_GRAPH_DEPTH),gen[LOCK_GRAPH_DEPTH],(LOCK_GRAPH_DEPTH)%class_count,&c,0,false,&a)==LOCK_DEPTH_CAPACITY,"depth-capacity");++cases;
 reset(1,LOCK_GRAPH_INSTANCES);OK(lock_graph_retire(&g,addr(3),gen[3]));OK(lock_graph_register(&g,addr(LOCK_GRAPH_INSTANCES),0,&next));CHECK(next>gen[LOCK_GRAPH_INSTANCES-1],"tombstone-reuse");++cases;
}
static void collection_windows(void){lock_context_t c=ctx(0);lock_attempt_t a;unsigned entry;
 reset(1,1);a=begin(0,c,false);lock_stamp_t after=stamp(20,0);after.collection=2;
 OK(lock_graph_acquired(&g,a,&c,true,false,stamp(10,0),after));
 CHECK(g.statistics[0].wait_invalid==1&&!g.statistics[0].wait_valid&&!g.statistics[0].wait_total,"collection-identity");++cases;
 OK(lock_graph_release_prepare(&g,addr(0),gen[0],&c,&entry));
 OK(lock_graph_release_sample(&g,0,entry,stamp(40,0)));lock_graph_release_finish(&g,0,entry);
 CHECK(g.statistics[0].hold_invalid==1&&!g.statistics[0].hold_valid&&!g.statistics[0].hold_max,"collection-hold-identity");++cases;
 reset(1,1);a=begin(0,c,false);lock_stamp_t before=stamp(10,0);after=stamp(20,0);before.collection=after.collection=0;
 OK(lock_graph_acquired(&g,a,&c,true,false,before,after));
 CHECK(g.statistics[0].wait_invalid==1&&!g.statistics[0].wait_valid,"collection-missing-identity");++cases;
}
static pthread_barrier_t barrier;
static lock_error_t results[2];
static void *cycle_worker(void *arg){unsigned i=(unsigned)(uintptr_t)arg;lock_context_t c=ctx(i);acquire(i,c);int r=pthread_barrier_wait(&barrier);CHECK(r==0||r==PTHREAD_BARRIER_SERIAL_THREAD,"barrier");lock_attempt_t a;results[i]=lock_graph_begin(&g,addr(1-i),gen[1-i],(1-i)%class_count,&c,0,false,&a);return NULL;}
static void *statistics_worker(void *arg){unsigned i=(unsigned)(uintptr_t)arg;lock_context_t c=ctx(i);for(unsigned n=0;n<1000;++n){acquire(i,c);release(i,c);}return NULL;}
static void concurrent(void){pthread_t threads[8];reset(2,2);CHECK(!pthread_barrier_init(&barrier,NULL,2),"barrier-init");
 for(unsigned i=0;i<2;++i)CHECK(!pthread_create(&threads[i],NULL,cycle_worker,(void*)(uintptr_t)i),"thread-create");
 for(unsigned i=0;i<2;++i)CHECK(!pthread_join(threads[i],NULL),"thread-join");
 CHECK((results[0]==LOCK_OK&&results[1]==LOCK_CYCLE)||(results[1]==LOCK_OK&&results[0]==LOCK_CYCLE),"concurrent-cycle-publication");pthread_barrier_destroy(&barrier);++cases;
 reset(1,8);for(unsigned i=0;i<8;++i)CHECK(!pthread_create(&threads[i],NULL,statistics_worker,(void*)(uintptr_t)i),"thread-create");
 for(unsigned i=0;i<8;++i)CHECK(!pthread_join(threads[i],NULL),"thread-join");
 CHECK(g.statistics[0].acquired==8000&&g.statistics[0].released==8000&&g.statistics[0].wait_total==80000,"concurrent-statistics");++cases;
}
int main(void){order();graphs();irq_usage();lifetime();interrupted_try();transfer();statistics();collection_windows();capacity();concurrent();printf("PASS actual-C cases=%u exhaustive_graphs=4096 concurrent_threads=8 acquisitions=8000\n",cases);return 0;}
