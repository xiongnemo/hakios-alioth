/* Host test of the call worker's actual APR packets and reply matching, with a pretend DSP. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>    /* (bzero, on Linux) */

#define APR_DOMAIN_APPS 5
#define APR_DOMAIN_ADSP 4
#define APR_MSG_TYPE_SEQ_CMD 2
#define APR_HDR_FIELD(type, bytes) ((type) << 8 | ((bytes) / 4) << 4)
#define APR_BASIC_RSP_RESULT 0x110e8u
struct apr_header {
	uint16_t field, size;
	uint8_t from_service, from_domain;
	uint16_t from_port;
	uint8_t to_service, to_domain;
	uint16_t to_port;
	uint32_t token, opcode;
};
struct test_channel { bool open; };
static struct { struct test_channel channel[1]; } glink = { .channel = {{true}} };
#define CHANNEL_APR 0
static bool audio_up = true;
static unsigned apr_lock;
#define lck_mtx_lock(lock) ((void)(lock))
#define lck_mtx_unlock(lock) ((void)(lock))
#define sleep_ms(ms) ((void)(ms))
#define tell(...) ((void)0)
#define UVA_LOG(...) ((void)0)
static int glink_send(struct test_channel *, const void *, uint32_t);
static bool voice_enabled(void) { return true; }       /* (hakios.adsp.c: boot-arg voice_audio=N, N >= 1) */
#include "../overlays/xnu/files/bsd/dev/umi_voice_audio_apr.inc"
#include "../overlays/xnu/files/bsd/dev/umi_voice_audio_session.inc"

static uint16_t expected_port;
static enum umi_voice_route expected_route;
static bool claimed;
int umi_voice_route_take(void) { assert(!claimed); claimed = true; return 0; }
int umi_voice_route_release(void) { assert(claimed); claimed = false; return 0; }
bool umi_voice_route_mic(void) { return claimed; }
int umi_voice_route_set(enum umi_voice_route route, unsigned percent)
{
	assert(claimed && route == expected_route && percent == 70);
	return 0;
}

static int glink_send(struct test_channel *channel, const void *packet, uint32_t bytes)
{
	const struct apr_header *cmd = packet;
	bool mailbox = cmd->opcode == UVA_MAILBOX_COMMAND;
	assert(channel->open && cmd->size == bytes);
	assert(cmd->from_domain == APR_DOMAIN_APPS && cmd->to_domain == APR_DOMAIN_ADSP);
	assert(cmd->from_port == (mailbox ? 0x103 : expected_port));
	if (mailbox) assert(cmd->to_port == 0 && cmd->to_service == 9 && bytes == sizeof(*cmd) + 20);
	struct apr_header rsp = { .from_domain = APR_DOMAIN_ADSP, .to_domain = APR_DOMAIN_APPS,
	    .from_service = cmd->to_service, .to_service = cmd->from_service, .from_port = cmd->to_port,
	    .token = cmd->token, .opcode = APR_BASIC_RSP_RESULT };
	uint32_t result[] = { cmd->opcode, 0 };
	if (cmd->opcode == 0x110ff || cmd->opcode == 0x11140 || cmd->opcode == 0x13169) {
		assert(cmd->to_port == 0);
		rsp.from_port = 32 + cmd->to_service;
	}
	/* Even the correct token from MVM to the other AP client must not complete this request. */
	rsp.to_port = cmd->from_port == 0x103 ? 6 : 0x103;
	(void)uva_apr_input(&rsp, (const uint8_t *)result, sizeof(result));
	assert(!uva_apr.done);
	rsp.to_port = cmd->from_port;
	assert(uva_apr_input(&rsp, (const uint8_t *)result, sizeof(result)));
	if (cmd->opcode == 0x11378) {
		assert(!uva_apr.done);
		rsp.opcode = 0x11379;
		assert(uva_apr_input(&rsp, (const uint8_t *)"2.4", 4));
	}
	assert(uva_apr.done);
	return 0;
}

static void test_call(uint32_t vsid, uint16_t port, enum umi_voice_route route)
{
	struct uva_config config = { .vsid = vsid, .cvp_version = 2, .volume_steps = 5, .stage = 3 };
	expected_port = port;
	expected_route = route;
	assert(uva_session_start(config, route, 0, 70) == 0 && uva_session.started);
	assert(uva_session_stop() == 0 && !claimed && !uva_session.started);
}

int main(void)
{
	uint32_t status;
	assert(umi_voice_mailbox_config(0x100002000ull, 0x20004000, &status) == 0 && status == 0);
	test_call(0x11c05000, 6, UMI_VOICE_SPEAKER);
	test_call(0x11c05000, 6, UMI_VOICE_RECEIVER);
	test_call(0x10c01000, 0, UMI_VOICE_RECEIVER);
	test_call(0x10c02000, 2, UMI_VOICE_SPEAKER);
	test_call(0x12345678, 0x103, UMI_VOICE_SPEAKER); /* legacy custom session */
	assert(umi_voice_mailbox_config(0x100002000ull, 0x20004000, &status) == 0 && status == 0);
	puts("voice APR: mailbox, passive ports, reply ownership, sequential calls and both routes passed");
	return 0;
}
