/* Included in the primitive harness. The only test interpositions are
 * pauses at the API/leaf boundaries, including after traversal before pin. */
#ifndef REGISTRY_SOURCE
#define REGISTRY_SOURCE "../kernel/src/core/task_registry.c"
#endif
#include REGISTRY_SOURCE
static task_t subjects[4];
static task_registry_guard_t guard;
#define OK_REG(op) CHECK((op)==TASK_REGISTRY_OK,#op)
static void begin_writer(void) { OK_REG(task_registry_enter(&guard)); }
static void end_writer(void) { OK_REG(task_registry_leave(&guard)); }

static void stage(unsigned i)
{
    task_t *task=subjects+i;
    memset(task,0,sizeof(*task));
    list_init(&task->registry_list);
    OK_REG(task_registry_identify(&guard,task));
    task->state_lock_lifecycle=task->lifecycle_generation;
    task->state_lock_ready=1;
    memset(task->name,'a',sizeof(task->name)-1);
    OK_REG(task_registry_publish(&guard,task));
}

static void create_registry(unsigned count)
{
    init(2);
    CHECK(task_registry_init(),"registry-init");
    for (unsigned i=0;i<count;i++) {
        begin_writer();
        stage(i);
        end_writer();
    }
}

static void *discover(void *arg)
{
    task_identity_snapshot_t copy={0};
    cpu=1;
    task_id_t id=*(task_id_t *)arg;
    CHECK(task_registry_identity(id,&copy)==TASK_REGISTRY_NOT_FOUND,"private-append");
    entered=1;
    while (!permit) sched_yield();
    OK_REG(task_registry_identity(id,&copy));
    CHECK(copy.handle.id==id && copy.name[0]=='b' && copy.name[30]=='b',"visibility");
    return NULL;
}

static void publication(void)
{
    create_registry(0);
    begin_writer();stage(0);
    pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,discover,&subjects->id),"launch");
    while (!entered) sched_yield();
    memset(subjects->name,'b',31);
    end_writer();
    permit=1;
    pthread_join(thread,NULL);
    begin_writer();stage(1);
    OK_REG(task_registry_unpublish(&guard,subjects+1));
    end_writer();
    task_identity_snapshot_t after;
    CHECK(task_registry_identity(2,&after)==TASK_REGISTRY_NOT_FOUND,"aborted-append");
}

static void *old_reader(void *arg)
{
    (void)arg;
    cpu=1;
    CHECK(rcu_read_lock(),"enter-old");
    task_t *first=lookup(1);
    CHECK(first==subjects,"find-head");
    task_handle_t identity=reference_to(first).handle;
    entered=1;
    while (!permit) sched_yield();
    CHECK(!calls && !first->registry_registered && first->id==identity.id,"old-address");
    CHECK(rcu_dereference(first->registry_list.next)==&subjects[1].registry_list,"old-link");
    CHECK(pin(first,identity,true)==TASK_REGISTRY_NOT_FOUND,"closed");
    CHECK(rcu_read_unlock(),"old-exit");
    return NULL;
}

static void removal(void)
{
    create_registry(3);
    pthread_t thread;
    task_registry_reference_t owner,other;
    OK_REG(task_registry_get_id(1,&owner));
    OK_REG(task_registry_get_id(1,&other));
    begin_writer();
    CHECK(task_registry_claim_reference(&guard,&owner)==TASK_REGISTRY_REFERENCED &&
        owner.task==subjects && !subjects->reap_claimed,"other-pin");
    end_writer();
    OK_REG(task_registry_put(&other));
    CHECK(!pthread_create(&thread,NULL,old_reader,NULL),"launch");
    while (!entered) sched_yield();
    begin_writer();
    OK_REG(task_registry_claim_reference(&guard,&owner));
    CHECK(!owner.task && !subjects->registry_references && subjects->reap_claimed &&
          task_registry_claim(&guard,subjects)==TASK_REGISTRY_INVALID,"one-claim");
    OK_REG(task_registry_claim(&guard,subjects+2));
    OK_REG(task_registry_claim(&guard,subjects+1));
    end_writer();
    CHECK(list_empty(&g_all_tasks),"last-node");
    CHECK(call_rcu(nodes,complete)==RCU_OK,"retire");
    pass();tick();pass();
    CHECK(!calls,"gp-before-reuse");
    permit=1;
    pthread_join(thread,NULL);
    pass();
    CHECK(calls==1,"reallocate");
    memset(subjects,0xa5,sizeof(*subjects));
    begin_writer();stage(0);end_writer();
    CHECK(task_registry_get((task_handle_t){1,1},&other)==TASK_REGISTRY_NOT_FOUND &&
        task_registry_get((task_handle_t){4,1},&other)==TASK_REGISTRY_STALE && !other.task,"old-generation");
    OK_REG(task_registry_get((task_handle_t){4,4},&other));
    CHECK(other.task==subjects,"new-address");
    OK_REG(task_registry_put(&other));
}

static void pages(void)
{
    create_registry(3);
    task_registry_capture_t page={.count=41};
    task_registry_reference_t refs[3]={{.task=subjects+3}};
    begin_writer();
    subjects[1].registry_references=UINT32_MAX;
    subjects[1].registry_ref_acquires=UINT32_MAX;
    CHECK(task_registry_capture(refs,3,0,&page)==TASK_REGISTRY_OVERFLOW && page.count==41 &&
        refs[0].task==subjects+3 && !subjects->registry_references,"unwind");
    subjects[1].registry_references=subjects[1].registry_ref_acquires=0;
    uint64_t lease=g_registry_lease;
    OK_REG(task_registry_capture(refs,1,1,&page));
    CHECK(page.count==1 && page.total==3 && refs[0].task==subjects+1,"offset");
    OK_REG(task_registry_put(refs));
    OK_REG(task_registry_get_id(1,refs));
    OK_REG(task_registry_put(refs));
    CHECK(g_registry_lease==lease,"reader-lease");
    end_writer();
    OK_REG(task_registry_validate(&page));
    OK_REG(task_registry_rename(3,"renamed"));
    CHECK(task_registry_validate(&page)==TASK_REGISTRY_STALE &&
        page.generation==g_task_registry_generation,"name-version");
    OK_REG(task_registry_capture(NULL,0,4,&page));
    CHECK(!page.count && page.total==3,"empty-page");
    task_registry_stats_t stats;
    OK_REG(task_registry_stats(&stats));
    CHECK(!stats.references_current && stats.references_acquired==3 &&
        stats.references_released==3 && stats.refused_references==1,"pin-stats");
}

static void *name_reader(void *arg)
{
    (void)arg;
    cpu=1;
    entered=1;
    do {
        task_identity_snapshot_t copy;
        OK_REG(task_registry_identity(1,&copy));
        for (unsigned j=1;j<31;j++) CHECK(copy.name[j]==copy.name[0],"torn-name");
        CHECK((copy.name[0]=='a'||copy.name[0]=='b') && !copy.name[31],"name");
        ++calls;
    } while (!permit);
    return NULL;
}
static void names(void)
{
    create_registry(1);
    pthread_t reader;
    CHECK(!pthread_create(&reader,NULL,name_reader,NULL),"reader");
    while (!entered || !calls) sched_yield();
    unsigned before=calls;
    for (unsigned i=0;i<20000;i++)
        OK_REG(task_registry_rename(1,i%2 ? "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"));
    permit=1;
    pthread_join(reader,NULL);
    CHECK(calls>before && g_task_registry_generation==1 && g_registry_observation==20001,"rename-progress");
}
static bool registry_case(const char *which)
{
    if (!strcmp(which,"publication")) publication();
    else if (!strcmp(which,"removal")) removal();
    else if (!strcmp(which,"pages")) pages();
    else if (!strcmp(which,"names")) names();
    else return false;
    return true;
}
