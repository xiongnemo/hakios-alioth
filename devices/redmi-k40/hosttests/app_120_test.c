/* The userland policy, with just the successful once initializer modelled here. */
#include "fakekernel.h"

typedef long dispatch_once_t;
static unsigned calls;
static void
dispatch_once_f(dispatch_once_t *token, void *ctx, void (*initialize)(void *))
{
	calls++;
	CHECK(*token == 0, "called for a busy or completed token");
	initialize(ctx);
	*token = -1L;
}
#include "app_120.h"

static void
arguments(void)
{
	CHECK(app120_mode(NULL) == 0 && app120_mode("") == 0, "default");
	CHECK(app120_mode("fr_min=120") == 0 && app120_mode("app_120=0") == 0, "explicit opt-out");
	CHECK(app120_mode("xapp_120=1 app_120=10") == 0 && app120_mode("app_120=1a") == 0, "whole words");
	CHECK(app120_mode("app_120=2 app_120=1") == 0, "ambiguous");
	CHECK(app120_mode("x=2 app_120=1   ") == 1 && app120_mode("app_120=2\tfr_log=1") == 2, "opt-in and observation");
}

static void
targets(void)
{
	const char *app = "/private/var/containers/Bundle/Application/ID/Demo.app/Demo";
	CHECK(app120_target(app, false) && !app120_target(app, true), "third party only");
	CHECK(app120_target("/var/containers/Bundle/Application/ID/A.app/PlugIns/W.appex/W", false), "extension");
	CHECK(app120_target("/var/mobile/Containers/Bundle/Application/ID/B.app/B", false), "mobile path");
	CHECK(app120_target("/Applications/A.app/A", false), "third-party image app");
	CHECK(app120_target("/Applications/A.app/PlugIns/W.appex/W", false), "image extension");
	CHECK(app120_target("/Applications/A.app/UI/N.app/N", false), "nested UI");
	CHECK(!app120_target("/Applications/A.app/A", true) && !app120_target("/System/F.app/F", false), "system");
	CHECK(!app120_target("/ApplicationsExtra/A.app/A", false), "exact directory");
	CHECK(!app120_target(NULL, false) && !app120_target("/usr/bin/tool", false), "not bundles");
	CHECK(!app120_target("/var/containers/Bundle/Application/ID/A.app/bin/helper", false), "helper");
}

static void
wrong_image(void)
{
	uint8_t id[] = {0xdc,0x2d,0xd4,0xc1,0x78,0x66,0x34,0x43,0x80,0x50,0xfc,0x91,0x5a,0x02,0x04,0xc1};
	CHECK(app120_layout(id, 0x1060, 0x1310, 0x1e10), "20F66");
	CHECK(!app120_layout(id, 0x1000, 24, 0x1000) && !app120_layout(id, 0x1008, 40, 0x1000), "both answers in bounds");
	CHECK(!app120_layout(id, 0x1000, 40, 0x1001) && !app120_layout(NULL, 0x1000, 40, 0x1000), "alignment and missing UUID");
	id[15] ^= 1;
	CHECK(!app120_layout(id, 0x1060, 0x1310, 0x1e10), "other image");
}

static void
observe(void)
{
	dispatch_once_t state[] = {0, 0, 0, 0};
	CHECK(!app120_apply(0, state) && !app120_apply(2, state), "no initializer");
	CHECK(calls == 0 && !state[0] && !state[1] && !state[2] && !state[3], "values untouched");
}

static void
published(void)
{
	dispatch_once_t flags[] = {1, 0, -1};
	uintptr_t p = (uintptr_t)flags, once = (uintptr_t)(flags + 2);
	CHECK(app120_flag(p, sizeof(flags), once, p) == 1, "read discontiguous flag");
	CHECK(app120_flag(p, sizeof(flags)-1, once, p) == -1, "incomplete predicate");
	CHECK(app120_flag(p, sizeof(flags), once, p + sizeof(flags)) == -1, "flag out of range");
	flags[2] = 1;
	CHECK(app120_flag(p, sizeof(flags), once, p) == -1 && flags[2] == 1, "leave busy alone");
	CHECK(app120_prefers(-1, 1) == -1 && app120_prefers(0, -1) == 0 && app120_prefers(1, -1) == -1, "unknown APT");
	CHECK(app120_prefers(1, 1) == 1 && app120_prefers(1, 0) == 0, "phone");
	CHECK(app120_disable(0xb0000, -1) == 1 && app120_disable(0xaffff, 0) == 0 &&
	    app120_disable(0, 0) == -1 && app120_disable(0, 1) == 1, "SDK and legacy fallback");
}

static void
opt_in(void)
{
	dispatch_once_t state[] = {0, 0, 0, 0};
	CHECK(app120_read(state) == -1 && app120_apply(1, state) == 3, "both opt-ins");
	CHECK(app120_read(state) == 1 && app120_read(state + 2) == 1, "both visible");
	CHECK(!app120_apply(1, state) && calls == 2, "once only");
}

static void
late(void)
{
	dispatch_once_t state[] = {-1L, 0, 0, 0};
	CHECK(app120_apply(1, state) == 2 && !app120_read(state) && app120_read(state + 2) == 1, "keep published false");
	state[0] = 17;
	CHECK(!app120_apply(1, state) && calls == 1 && state[0] == 17 && app120_read(state) == -1, "avoid busy token");
}

static const struct fake_scenario scenarios[] = {
	{"arguments", arguments}, {"targets", targets}, {"wrong_image", wrong_image},
	{"observe", observe}, {"published", published}, {"opt_in", opt_in}, {"late", late},
};
FAKE_MAIN(scenarios)
