/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Spinlock use checking, after Linux's lockdep. A lock's class is the place
 * that initialised it. For each class it is kept whether it was ever taken in
 * an interrupt, whether ever with interrupts on, and which classes are taken
 * while it is held. Two things are reported, each once:
 *
 *  - a class taken in an interrupt is, or is held while taking, one that is
 *    taken with interrupts on: the interrupt can arrive on the CPU holding
 *    that one;
 *  - two classes are taken in both orders.
 *
 * It takes no lock but its own raw one, allocates nothing, and prints only
 * from an unlock which leaves the CPU holding nothing with interrupts on.
 */

#define TAG "lockcheck"
#include<defines.h>
#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<string.h>
#include<kernel/core/irq.h>
#include<kernel/core/kernel.h>
#include<kernel/core/log.h>
#include<kernel/core/panic.h>
#include<kernel/core/spinlock.h>
#include<kernel/core/lockcheck.h>
#include<kernel/soc/cpu.h>
#include<platform.h>
#include<irqflags.h>

#define CLASS_COUNT 1024U
#define CLASS_WORDS (CLASS_COUNT/64U)
#define HELD_COUNT 24U
#define REPORT_COUNT 8U

#define USED_IRQ 0x1U
#define USED_ENABLED 0x2U

typedef struct lock_class{
	// NULL while the slot is free
	const char*site;
	unsigned usage;
	// first takers of each kind
	void*irq_at,*enabled_at;
	bool irq_reported,nested_reported,quiet;
}lock_class;

typedef enum report_kind{
	REPORT_IRQ,
	REPORT_ORDER,
	REPORT_NESTED,
	REPORT_FULL,
}report_kind;

typedef struct lock_report{
	report_kind kind;
	unsigned first,second;
	void*at;
}lock_report;

typedef struct lock_held{
	const spinlock*lock;
	unsigned cls;
	bool irq;
}lock_held;

typedef struct lock_cpu{
	lock_held held[HELD_COUNT];
	unsigned depth;
	// the checker itself is running here: what it takes is not followed
	bool busy;
}lock_cpu;

static lock_class classes[CLASS_COUNT];
// bit b of after[a]: b has been taken with a held, directly or through others
static uint64_t after[CLASS_COUNT][CLASS_WORDS];
static lock_report reports[REPORT_COUNT];
static unsigned report_count,quiet_reports;
static bool full_reported;
static spinlock checker_lock;
static lock_cpu cpus[CPU_MAX_COUNT];

// not every architecture has an arch_spin_lock()
static void checker_enter(void){
	while(arch_spin_trylock(&checker_lock))cpu_relax();
}

static bool reaches(unsigned a,unsigned b){
	return __atomic_load_n(&after[a][b/64U],__ATOMIC_RELAXED)&(UINT64_C(1)<<(b%64U));
}

static int class_of(const char*site){
	unsigned start=(unsigned)(((uintptr_t)site>>3)%CLASS_COUNT);
	for(unsigned i=0;i<CLASS_COUNT;i++){
		unsigned n=(start+i)%CLASS_COUNT;
		const char*found=__atomic_load_n(&classes[n].site,__ATOMIC_ACQUIRE);
		if(!found&&__atomic_compare_exchange_n(&classes[n].site,&found,site,false,
			__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return (int)n;
		// a failed exchange left what won the slot in found
		if(found==site)return (int)n;
	}
	return -1;
}

// checker_lock held
static void report(report_kind kind,unsigned first,unsigned second,void*at){
	if(classes[first].quiet||classes[second].quiet){
		__atomic_add_fetch(&quiet_reports,1,__ATOMIC_RELAXED);
		return;
	}
	if(report_count>=REPORT_COUNT)return;
	reports[report_count]=(lock_report){kind,first,second,at};
	__atomic_store_n(&report_count,report_count+1,__ATOMIC_RELEASE);
}

// checker_lock held: irq is used in interrupts and comes before enabled
static void report_irq(unsigned irq,unsigned enabled){
	if(classes[enabled].irq_reported)return;
	classes[enabled].irq_reported=true;
	report(REPORT_IRQ,irq,enabled,classes[enabled].enabled_at);
}

// checker_lock held: what is unsafe among what comes before a and after b
static void check_chain(unsigned a,unsigned b){
	unsigned irq=CLASS_COUNT;
	for(unsigned i=0;i<CLASS_COUNT&&irq==CLASS_COUNT;i++)
		if((i==a||reaches(i,a))&&(classes[i].usage&USED_IRQ))irq=i;
	if(irq==CLASS_COUNT)return;
	for(unsigned i=0;i<CLASS_COUNT;i++)
		if((i==b||reaches(b,i))&&(classes[i].usage&USED_ENABLED))report_irq(irq,i);
}

// checker_lock held: b is taken with a held
static void add_edge(unsigned a,unsigned b,void*at){
	uint64_t set[CLASS_WORDS];
	if(a==b||reaches(a,b))return;
	if(reaches(b,a))report(REPORT_ORDER,a,b,at);
	memcpy(set,after[b],sizeof(set));
	set[b/64U]|=UINT64_C(1)<<(b%64U);
	for(unsigned i=0;i<CLASS_COUNT;i++){
		if(i!=a&&!reaches(i,a))continue;
		for(unsigned w=0;w<CLASS_WORDS;w++)
			__atomic_or_fetch(&after[i][w],set[w],__ATOMIC_RELAXED);
	}
	check_chain(a,b);
}

// checker_lock held
static void add_usage(unsigned cls,unsigned used,void*at){
	lock_class*c=&classes[cls];
	if(!(used&~c->usage))return;
	if(used&USED_IRQ)c->irq_at=at;
	if(used&USED_ENABLED)c->enabled_at=at;
	__atomic_or_fetch(&c->usage,used,__ATOMIC_RELAXED);
	check_chain(cls,cls);
}

void lockcheck_acquire(const spinlock*s,bool trylock,void*at){
	bool enabled=!arch_irqs_disabled();
	if(!s->site||kern_panic_in_progress())return;
	uintn_t flags=arch_local_irq_save();
	cpu*c=cpu_get_current();
	if(!c||c->index>=CPU_MAX_COUNT||cpus[c->index].busy)goto out;
	lock_cpu*lc=&cpus[c->index];
	lc->busy=true;
	bool irq=c->irq_frame!=NULL;
	// a task holding nothing: drop what a switch or another CPU left here
	if(!irq&&!c->spinlock_depth)lc->depth=0;
	int found=class_of(s->site);
	if(found<0){
		if(!__atomic_exchange_n(&full_reported,true,__ATOMIC_RELAXED)){
			checker_enter();
			report(REPORT_FULL,0,0,at);
			arch_spin_unlock(&checker_lock);
		}
		goto done;
	}
	unsigned cls=(unsigned)found;
	// a trylock cannot deadlock an interrupt it is taken in
	unsigned used=irq?(trylock?0:USED_IRQ):(enabled?USED_ENABLED:0);
	bool nested=false;
	bool news=(used&~__atomic_load_n(&classes[cls].usage,__ATOMIC_RELAXED))!=0;
	for(unsigned i=0;i<lc->depth;i++){
		if(lc->held[i].irq!=irq)continue;
		if(lc->held[i].cls==cls)nested=true;
		else if(!trylock&&!reaches(lc->held[i].cls,cls))news=true;
	}
	if(news||(nested&&!classes[cls].nested_reported)){
		checker_enter();
		add_usage(cls,used,at);
		// nor does a trylock wait for what is held, so it orders nothing
		if(!trylock)for(unsigned i=0;i<lc->depth;i++)
			if(lc->held[i].irq==irq)add_edge(lc->held[i].cls,cls,at);
		// order within one class needs an annotation there is none of yet
		if(nested&&!classes[cls].nested_reported){
			classes[cls].nested_reported=true;
			report(REPORT_NESTED,cls,cls,at);
		}
		arch_spin_unlock(&checker_lock);
	}
	if(lc->depth<HELD_COUNT)lc->held[lc->depth++]=(lock_held){s,cls,irq};
done:
	lc->busy=false;
out:
	arch_local_irq_restore(flags);
}

static void print_reports(void){
	lock_report found[REPORT_COUNT];
	unsigned count;
	cpu_atomic_enter();
	cpu*c=cpu_get_current();
	lock_cpu*lc=&cpus[c->index];
	lc->busy=true;
	uintn_t flags=arch_local_irq_save();
	checker_enter();
	count=report_count;
	memcpy(found,reports,count*sizeof(found[0]));
	__atomic_store_n(&report_count,0,__ATOMIC_RELEASE);
	arch_spin_unlock(&checker_lock);
	arch_local_irq_restore(flags);
	for(unsigned i=0;i<count;i++){
		lock_class*a=&classes[found[i].first],*b=&classes[found[i].second];
		if(found[i].kind==REPORT_IRQ)warning(
			"lock %s, taken in an interrupt at %p, comes before lock %s, taken with interrupts on at %p",
			a->site,a->irq_at,b->site,found[i].at
		);
		else if(found[i].kind==REPORT_ORDER)warning(
			"lock order inversion: %s taken at %p with %s held, which has been taken the other way round",
			b->site,found[i].at,a->site
		);
		else if(found[i].kind==REPORT_NESTED)
			log_info("lock %s nests in its own class at %p: that order is not checked",a->site,found[i].at);
		else log_warn("all %u lock classes are used: locks initialised elsewhere are not checked",CLASS_COUNT);
	}
	lc->busy=false;
	cpu_atomic_exit();
}

void lockcheck_release(const spinlock*s){
	if(kern_panic_in_progress())return;
	uintn_t flags=arch_local_irq_save();
	cpu*c=cpu_get_current();
	if(!c||c->index>=CPU_MAX_COUNT||cpus[c->index].busy){
		arch_local_irq_restore(flags);
		return;
	}
	lock_cpu*lc=&cpus[c->index];
	for(unsigned i=lc->depth;i--;){
		if(lc->held[i].lock!=s)continue;
		memmove(&lc->held[i],&lc->held[i+1],(lc->depth-i-1)*sizeof(lc->held[0]));
		lc->depth--;
		break;
	}
	arch_local_irq_restore(flags);
	if(unlikely(__atomic_load_n(&report_count,__ATOMIC_ACQUIRE))&&
		!c->irq_frame&&!c->spinlock_depth&&!arch_irqs_disabled())print_reports();
}

void lockcheck_test_quiet(const spinlock*s){
	int cls=s->site?class_of(s->site):-1;
	if(cls>=0)classes[cls].quiet=true;
}

unsigned lockcheck_test_reports(void){
	return __atomic_load_n(&quiet_reports,__ATOMIC_RELAXED);
}
