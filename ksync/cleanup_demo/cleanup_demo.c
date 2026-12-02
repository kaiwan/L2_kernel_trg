// SPDX-License-Identifier: GPL-2.0
/*
 * A small tour of scope-based resource management
 * (include/linux/cleanup.h), as of Linux 6.18.
 *
 * All demos run once at insmod; read the narrative with 'dmesg'.
 * A "noisy" dummy resource logs every get/put, so you can see exactly
 * when - and in what order - the compiler-inserted cleanups run.
 *
 *  [1] __free() + no_free_ptr() / return_ptr()
 *  [2] retain_and_null_ptr()                       (6.16+)
 *  [3] DEFINE_CLASS() / CLASS()
 *  [4] guard(mutex)
 *  [5] scoped_guard(spinlock_irqsave) and scoped_guard(mutex_try)
 *  [6] ACQUIRE() / ACQUIRE_ERR()                    (6.17+)
 *  [G1] gotcha: declaration order vs. LIFO cleanup
 *  [G2] gotcha: 'break' inside scoped_guard()
 *
 * Co-authored with Claude (Opus 5.5)
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/version.h>
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 17, 0)
#error "cleanup_demo needs Linux 6.17+ (ACQUIRE/ACQUIRE_ERR)"
#endif

#include <linux/cleanup.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

static DEFINE_MUTEX(demo_mutex);
static DEFINE_SPINLOCK(demo_slock);
static unsigned long demo_counter;	/* protected by demo_slock */

static const char *mutex_state(void)
{
	/* Note: tells us *someone* holds it - good enough for a demo */
	return mutex_is_locked(&demo_mutex) ? "locked" : "unlocked";
}

/* ------------------------------------------------------------------ */
/* The "noisy" resource: logs its own lifetime                         */
/* ------------------------------------------------------------------ */
struct noisy {
	char name[16];
	struct noisy *child;	/* owned: released along with the parent */
};

static struct noisy *noisy_get(const char *name)
{
	struct noisy *n = kzalloc(sizeof(*n), GFP_KERNEL);

	if (!n)
		return NULL;
	strscpy(n->name, name);
	pr_info("    + get %s\n", n->name);
	return n;
}

static void noisy_put(struct noisy *n)
{
	while (n) {		/* iterative, not recursive */
		struct noisy *child = n->child;

		pr_info("    - put %s\n", n->name);
		kfree(n);
		n = child;
	}
}

/*
 * The NULL test is deliberate (see cleanup.h): after no_free_ptr() the
 * compiler sees 'if (NULL) ...' and drops the call on the success path.
 */
DEFINE_FREE(noisy, struct noisy *, if (_T) noisy_put(_T))

/* ------------------------------------------------------------------ */
/* [1] __free() + no_free_ptr() / return_ptr()                         */
/* ------------------------------------------------------------------ */
static struct noisy *build_pair(bool fail)
{
	struct noisy *parent __free(noisy) = noisy_get("parent");

	if (!parent)
		return NULL;

	struct noisy *child __free(noisy) = noisy_get("child");

	if (!child)
		return NULL;			/* parent released here */

	if (fail) {
		pr_info("    simulated failure -> early return\n");
		return NULL;			/* child, then parent (LIFO) */
	}

	parent->child = no_free_ptr(child);	/* ownership moves into parent */
	return_ptr(parent);			/* ...and out to the caller */
}

static void __init demo_free(void)
{
	pr_info("[1] __free() + no_free_ptr()/return_ptr()\n");

	pr_info("  (a) failure path:\n");
	if (!build_pair(true))
		pr_info("    build_pair() returned NULL; nothing leaked\n");

	pr_info("  (b) success path:\n");
	struct noisy *pair __free(noisy) = build_pair(false);

	if (pair)
		pr_info("    caller got %s owning %s; released at this function's '}'\n",
			pair->name, pair->child->name);
}

/* ------------------------------------------------------------------ */
/* [2] retain_and_null_ptr(): callee consumes the object on success    */
/* ------------------------------------------------------------------ */
static struct noisy *registry;	/* owns one object; freed at rmmod */

static int registry_add(struct noisy *n, bool fail)
{
	if (fail || registry)
		return -EBUSY;
	registry = n;			/* takes ownership on success only */
	return 0;
}

static int register_one(const char *name, bool fail)
{
	struct noisy *n __free(noisy) = noisy_get(name);
	int ret;

	if (!n)
		return -ENOMEM;

	ret = registry_add(n, fail);
	if (!ret)
		retain_and_null_ptr(n);	/* consumed: disarm our cleanup */
	return ret;			/* on failure, n is released here */
}

static void __init demo_retain(void)
{
	int ret;

	pr_info("[2] retain_and_null_ptr()\n");

	pr_info("  (a) registry_add() fails:\n");
	ret = register_one("reg-A", true);
	pr_info("    ret=%d\n", ret);

	pr_info("  (b) registry_add() succeeds:\n");
	ret = register_one("reg-B", false);
	pr_info("    ret=%d; reg-B now owned by the registry (put at rmmod)\n", ret);
}

/* ------------------------------------------------------------------ */
/* [3] DEFINE_CLASS() / CLASS(): a value type, like CLASS(fd, f)(fd)   */
/* ------------------------------------------------------------------ */
struct ticket {
	int id;			/* < 0: open failed (holds -errno) */
};

static struct ticket ticket_open(int id)
{
	if (id < 0)
		return (struct ticket){ .id = -EINVAL };
	pr_info("    + %s(%d)\n", __func__, id);
	return (struct ticket){ .id = id };
}

static void ticket_close(struct ticket t)
{
	if (t.id < 0)
		return;		/* nothing was opened */
	pr_info("    - %s(%d)\n", __func__, t.id);
}

/*         name    type           destructor       constructor     ctor args */
DEFINE_CLASS(ticket, struct ticket, ticket_close(_T), ticket_open(id), int id)

static void __init demo_class(void)
{
	pr_info("[3] DEFINE_CLASS()/CLASS()\n");

	for (int i = 1; i <= 2; i++) {
		CLASS(ticket, t)(i);

		pr_info("    using ticket %d\n", t.id);
	}				/* destructor runs at the end of EACH iteration */

	CLASS(ticket, bad)(-1);

	if (bad.id < 0)
		pr_info("    open failed (%d); its destructor will be a no-op\n", bad.id);
}

/* ------------------------------------------------------------------ */
/* [4] guard(mutex): held until the enclosing scope ends               */
/* ------------------------------------------------------------------ */
static int peek_under_lock(void)
{
	pr_info("    return-expression evaluated with mutex %s\n", mutex_state());
	return 0;
}

static int guarded_op(int x)
{
	guard(mutex)(&demo_mutex);
	pr_info("    %s(%d): mutex %s\n", __func__, x, mutex_state());

	if (x < 0)
		return -EINVAL;		/* unlock happens here...           */
	return peek_under_lock();	/* ...and here, AFTER this call runs */
}

static void __init demo_guard(void)
{
	int ret;

	pr_info("[4] guard(mutex)\n");

	ret = guarded_op(-1);
	pr_info("    returned %d; mutex now %s\n", ret, mutex_state());

	ret = guarded_op(1);
	pr_info("    returned %d; mutex now %s\n", ret, mutex_state());
}

/* ------------------------------------------------------------------ */
/* [5] scoped_guard(): held only for the next statement/block          */
/* ------------------------------------------------------------------ */
static void __init demo_scoped_guard(void)
{
	bool ran = false;

	pr_info("[5] scoped_guard()\n");

	scoped_guard(spinlock_irqsave, &demo_slock) {
		demo_counter++;
		pr_info("    inside  spinlock_irqsave: irqs_disabled=%d\n",
			irqs_disabled());
	}
	pr_info("    outside spinlock_irqsave: irqs_disabled=%d (no 'flags' var needed)\n",
		irqs_disabled());

	/* Conditional form: the body is skipped if the trylock fails */
	scoped_guard(mutex, &demo_mutex) {
		scoped_guard(mutex_try, &demo_mutex)
			ran = true;	/* can't happen: we already hold it */
	}
	pr_info("    scoped_guard(mutex_try) on a held mutex: body %s\n",
		ran ? "RAN (unexpected!)" : "skipped");
}

/* ------------------------------------------------------------------ */
/* [6] ACQUIRE() / ACQUIRE_ERR(): conditional locks with an errno      */
/* ------------------------------------------------------------------ */
static int intr_op(void)
{
	int rc;

	ACQUIRE(mutex_intr, lock)(&demo_mutex);
	rc = ACQUIRE_ERR(mutex_intr, &lock);
	if (rc)
		return rc;		/* e.g. -EINTR: nothing to unlock */

	pr_info("    %s: acquired, mutex %s\n", __func__, mutex_state());
	return 0;			/* unlocked here */
}

static int try_op(void)
{
	int rc;

	ACQUIRE(mutex_try, lock)(&demo_mutex);
	rc = ACQUIRE_ERR(mutex_try, &lock);
	if (rc)
		return rc;		/* -EBUSY: not acquired, nothing to unlock */

	pr_info("    %s: acquired\n", __func__);
	return 0;
}

static void __init demo_acquire(void)
{
	int rc;

	pr_info("[6] ACQUIRE()/ACQUIRE_ERR()\n");

	rc = intr_op();
	pr_info("    intr_op() -> %d; mutex now %s\n", rc, mutex_state());

	scoped_guard(mutex, &demo_mutex)
		rc = try_op();		/* we hold it, so the trylock must fail */
	pr_info("    try_op() while held -> %d (-EBUSY == %d expected); mutex now %s\n",
		rc, -EBUSY, mutex_state());
}

/* ------------------------------------------------------------------ */
/* [G1] Gotcha: cleanups run in REVERSE declaration order              */
/* ------------------------------------------------------------------ */
/* A release that must run under demo_mutex (like remove_free() in cleanup.h's DOC) */
static void tracked_put(struct noisy *n)
{
	pr_info("    %s(%s): mutex %s%s\n", __func__, n->name, mutex_state(),
		mutex_is_locked(&demo_mutex) ? "" : "   <-- BUG: needed the lock!");
	noisy_put(n);
}

DEFINE_FREE(tracked, struct noisy *, if (_T) tracked_put(_T))

static int __init gotcha_order_bad(void)
{
	struct noisy *n __free(tracked) = NULL;	/* declared 1st => cleaned up LAST */

	guard(mutex)(&demo_mutex);			/* declared 2nd => unlocked FIRST */
	n = noisy_get("obj");
	if (!n)
		return -ENOMEM;
	return -EIO;					/* simulated error */
}

static int __init gotcha_order_good(void)
{
	guard(mutex)(&demo_mutex);
	struct noisy *n __free(tracked) = noisy_get("obj");	/* declare + init here */

	if (!n)
		return -ENOMEM;
	return -EIO;
}

static void __init gotcha_order(void)
{
	int ret;

	pr_info("[G1] gotcha: declaration order (the cleanup needs the lock)\n");

	pr_info("  (a) WRONG: '__free() var = NULL' at the top, guard() after it:\n");
	ret = gotcha_order_bad();
	pr_info("    ret=%d\n", ret);

	pr_info("  (b) RIGHT: guard() first, then declare+init the __free() var:\n");
	ret = gotcha_order_good();
	pr_info("    ret=%d\n", ret);
}

/* ------------------------------------------------------------------ */
/* [G2] Gotcha: scoped_guard() is a hidden for-loop                    */
/* ------------------------------------------------------------------ */
static void __init gotcha_break(void)
{
	int i;

	pr_info("[G2] gotcha: 'break' inside scoped_guard()\n");

	pr_info("  (a) WRONG: break meant to stop the outer loop at i=1:\n");
	for (i = 0; i < 3; i++) {
		scoped_guard(spinlock, &demo_slock) {
			if (i == 1)
				break;	/* only leaves scoped_guard's own loop! */
			demo_counter++;
		}
		pr_info("    after guarded block, i=%d\n", i);
	}
	pr_info("    outer loop ran to i=%d (it never stopped at 1)\n", i);

	pr_info("  (b) RIGHT: plain guard() in the loop body:\n");
	for (i = 0; i < 3; i++) {
		guard(spinlock)(&demo_slock);
		if (i == 1)
			break;		/* leaves the for-loop; unlock still runs */
		demo_counter++;
		pr_info("    i=%d done\n", i);
	}
	pr_info("    loop stopped at i=%d as intended\n", i);
}

/* ------------------------------------------------------------------ */
static int __init cleanup_demo_init(void)
{
	pr_info("=== scope-based cleanup demo: start ===\n");
	demo_free();
	demo_retain();
	demo_class();
	demo_guard();
	demo_scoped_guard();
	demo_acquire();
	gotcha_order();
	gotcha_break();

	scoped_guard(spinlock_irqsave, &demo_slock)
		pr_info("=== done (demo_counter=%lu); 'rmmod cleanup_demo' to release reg-B ===\n",
			demo_counter);
	return 0;
}

static void __exit cleanup_demo_exit(void)
{
	pr_info("rmmod: releasing the registry\n");
	noisy_put(registry);
	registry = NULL;
}

module_init(cleanup_demo_init);
module_exit(cleanup_demo_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Tour of scope-based cleanup helpers (linux/cleanup.h)");
