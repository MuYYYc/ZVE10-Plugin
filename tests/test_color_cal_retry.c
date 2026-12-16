/* Host-only tests for the preference timer. All device callbacks are NULL.
 * Build with src/zvp_color_cal.c -Iinclude -lm. No plugin entry point. */
#include "zvp_color_cal.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef zvp_color_cal_ctx_t Cal;
static zvp_cal_cfg_disk_t saved;
static unsigned writes, fail_writes, removes;
static int exists;

static int store(const char *dir, const char *path, const void *data, size_t n)
{
    (void)dir; (void)path;
    assert(n == sizeof saved);
    ++writes;
    if (fail_writes) { --fail_writes; return -EIO; }
    memcpy(&saved, data, n);
    exists = 1;
    return 0;
}

static int load(const char *path, void *buf, size_t cap, size_t *len)
{
    (void)path;
    if (!exists) return -ENOENT;
    assert(cap >= sizeof saved);
    memcpy(buf, &saved, sizeof saved);
    *len = sizeof saved;
    return 0;
}

static int erase(const char *path)
{
    (void)path;
    ++removes;
    exists = 0;
    return 0;
}

static const zvp_color_cal_platform_ops_t ops = {
    .read_file = load, .atomic_write_file = store, .remove_file = erase
};

static void reopen(Cal *c)
{
    zvp_color_cal_init(c, &ops);
    (void)zvp_color_cal_boot_activate(c);
    assert(!c->ops.phys_read && !c->ops.phys_write && !c->retry_stopped);
}

static void seed(Cal *c, int enabled, int monitor)
{
    fail_writes = removes = 0;
    zvp_color_cal_init(c, &ops);
    c->enabled = enabled;
    c->monitor_lut = monitor;
    c->params.vals[0] = 7;
    assert(zvp_color_cal_flush_cfg(c) == 0);
    writes = 0;
    reopen(c);
    assert(c->enabled == enabled && c->monitor_lut == monitor);
    assert(c->params.vals[0] == 7);
}

static void attempts(Cal *c, unsigned count, uint64_t start)
{
    for (unsigned i=0; i<count; ++i)
        zvp_color_cal_tick(c, start + i*500u);
}

static void no_display(int enabled, int monitor, unsigned step, uint64_t start)
{
    Cal c;
    seed(&c,enabled,monitor);
    zvp_cal_cfg_disk_t original = saved;
    unsigned changed = 0;
    for (uint64_t dt=0; dt<=60000; dt+=step) {
        unsigned prev = c.cal_retry_failures;
        zvp_color_cal_tick(&c,start+dt);
        if (c.cal_retry_failures != prev) {
            assert(++changed <= 20 && c.cal_retry_failures == changed);
            assert(c.retry_stopped == (changed==20));
            if (changed==20) assert(dt>=9500);
        }
    }
    assert(changed == ((enabled || monitor) ? 20u : 0u));
    assert(!c.enabled && !c.boot_reapply_stage && !c.settle_pending);
    assert(!c.src_sync_pending && !zvp_color_cal_needs_fast_tick(&c));
    assert(!saved.enabled && saved.monitor_lut == monitor && writes == (unsigned)enabled);
    assert(!memcmp(saved.profiles,original.profiles,sizeof saved.profiles));
    uint64_t stopped = c.last_retry_ms;
    zvp_color_cal_tick(&c,start+3600000);
    assert(c.last_retry_ms==stopped && !removes);
    assert(!zvp_color_cal_verify_once(&c));
    reopen(&c);
    assert(!c.enabled && c.monitor_lut==monitor && c.params.vals[0]==7);
}

/* Model the readiness flags seen by the scheduler, without simulating any
 * rendering. Sample before a due stage or after all such stages have ended. */
static void ready_at(unsigned failures, int monitor)
{
    Cal c;
    seed(&c,1,monitor);
    attempts(&c, failures, 1);
    assert(c.cal_retry_failures == failures);
    c.factory_captured = c.has_applied = true;
    uint64_t now = failures ? (failures-1)*500+2 : 1;
    assert(!c.boot_reapply_due_ms || c.boot_reapply_due_ms > now);
    zvp_color_cal_tick(&c,now);
    assert(!c.cal_retry_failures && c.enabled && !c.retry_stopped);
    assert(!zvp_color_cal_needs_fast_tick(&c) && !writes && saved.enabled);
    c.factory_captured = c.has_applied = false;
    attempts(&c,19,now+500);
    assert(c.enabled && !c.retry_stopped && c.cal_retry_failures==19);
}

static void clocks_and_edits(void)
{
    Cal c;
    seed(&c,1,0);
    for (unsigned i=0; i<2000; ++i) zvp_color_cal_tick(&c,0);
    assert(c.cal_retry_failures==1);
    zvp_color_cal_tick(&c,499);
    assert(c.cal_retry_failures==1);
    zvp_color_cal_tick(&c,500);
    zvp_color_cal_tick(&c,3);
    assert(c.cal_retry_failures==2);
    zvp_color_cal_tick(&c,60000);
    assert(c.cal_retry_failures==3);
    attempts(&c,17,60500);
    assert(c.retry_stopped && writes==1);
    assert(!zvp_color_cal_toggle_compare(&c,70000));
    assert(!c.enabled && c.retry_stopped);
    (void)zvp_color_cal_set_enabled(&c,true,true,71000);
    assert(!c.retry_stopped && !c.cal_retry_failures && saved.enabled);
    attempts(&c,19,72000);
    assert(c.enabled && !c.retry_stopped && writes==2);
    (void)zvp_color_cal_set_enabled(&c,false,true,82000);
    zvp_color_cal_tick(&c,90000);
    assert(!c.retry_stopped && !c.enabled && !saved.enabled && writes==3);
}

static void storage(unsigned errors)
{
    Cal c;
    seed(&c,1,0);
    fail_writes = errors;
    attempts(&c,20,1);
    assert(c.retry_stopped && !c.enabled && writes==1);
    for (unsigned i=0; i<10; ++i) zvp_color_cal_tick(&c,10101+i*600);
    assert(writes==(errors<4 ? errors+1 : 4));
    assert(saved.enabled==(errors>=4) && !c.cfg_dirty);
    assert(c.retry_save_failures==(errors>=4 ? 4 : 0));
    assert(!zvp_color_cal_needs_fast_tick(&c));
    assert(c.retry_stopped && !c.enabled && c.cal_retry_failures==20);
}

static void test_other_pending_work(void)
{
    Cal c;
    seed(&c,1,1);
    attempts(&c,19,1);
    c.settle_pending = true;
    c.src_sync_pending = true;
    zvp_color_cal_tick(&c,9501);
    assert(!c.src_sync_pending && !c.settle_pending && !c.boot_reapply_stage);
    assert(c.retry_stopped && !c.enabled && c.monitor_lut==1);
    assert(!zvp_color_cal_needs_fast_tick(&c));
    (void)zvp_color_cal_set_monitor_lut(&c,0,true,9600);
    assert(!c.retry_stopped && !c.cal_retry_failures && !saved.monitor_lut);
    assert(!c.enabled && !saved.enabled);
    (void)zvp_color_cal_set_enabled(&c,true,true,9800);
    /* 10000 - 9501 = 499: a manual edit resets the budget, not the clock. */
    zvp_color_cal_tick(&c,10000);
    assert(!c.cal_retry_failures && c.enabled);
    attempts(&c,19,10001);
    assert(c.cal_retry_failures==19 && c.enabled);
    zvp_color_cal_tick(&c,19501);
    assert(c.retry_stopped && !c.enabled);
    (void)zvp_color_cal_step_param(&c,ZVP_CAL_PARAM_TEMP,1,20100);
    assert(!c.retry_stopped && c.enabled && !c.cal_retry_failures);
    assert(c.params.vals[0]==8);
    attempts(&c,20,21000);
    assert(c.retry_stopped && !c.enabled && !saved.enabled);
    assert(!zvp_color_cal_shutdown_reset(&c,true));
    assert(!c.retry_stopped && !c.cal_retry_failures && !c.retry_started);
    assert(!exists);
}

static void test_boot_stages(void)
{
    Cal c;
    seed(&c,1,0);
    const unsigned t[] = {1,1200,1201,3000,3001,6000,6001};
    const unsigned st[] = {1,1,2,2,3,3,0};
    for (unsigned i=0; i<sizeof(t)/sizeof(t[0]); ++i) {
        zvp_color_cal_tick(&c,t[i]);
        assert(c.boot_reapply_stage==st[i] && !c.retry_stopped && !writes);
    }
    c.factory_captured = c.has_applied = true;
    for (unsigned i=6002; i<3600001; i+=101) zvp_color_cal_tick(&c,i);
    assert(c.enabled && saved.enabled && !c.retry_stopped && !writes && !removes);
    assert(!c.cal_retry_failures && !zvp_color_cal_needs_fast_tick(&c));
}

static void test_initial_state(void)
{
    Cal c;
    exists = 0;
    writes = removes = 0;
    reopen(&c);
    attempts(&c,40,1);
    assert(!writes && !removes && !c.retry_stopped && !c.enabled);
    seed(&c,1,1);
    saved.crc32 ^= 1u;
    reopen(&c);
    attempts(&c,40,1);
    assert(!writes && !removes && !c.retry_stopped && !c.enabled && !c.monitor_lut);
}

int main(void)
{
    const unsigned steps[]={1,16,83,500,1100};
    const uint64_t starts[]={0,1,4294967290ULL};
    for (int m=0; m<ZVP_CAL_MON_COUNT; ++m) {
        for (int e=0; e<=1; ++e)
            for (unsigned i=0; i<5; ++i)
                for (unsigned j=0; j<3; ++j)
                    no_display(e,m,steps[i],starts[j]);
        for (unsigned n=0; n<20; ++n) ready_at(n,m);
    }
    test_initial_state();
    test_other_pending_work();
    test_boot_stages();
    puts("Missing/invalid settings, pending work, monitor restart and boot-stage timing passed");
    clocks_and_edits();
    for (unsigned i=0; i<6; ++i) storage(i);
    puts("150 schedules, 100 readiness transitions, clock/edits, 6 save cases passed");
    return 0;
}
