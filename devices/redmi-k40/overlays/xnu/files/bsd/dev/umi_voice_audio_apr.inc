/* SPDX-License-Identifier: BSD-2-Clause
 * Included before apr_input(). Voice services have their own reply ownership.
 * apr_lock serializes senders; the link thread only publishes a completed reply.
 * From the Mi 10 (umi) port (xm6661885/hakios-xnu-kernel-umi-fixes). The mailbox and the passive call session
 * are different APR clients of MVM. Match the returning packet to the actual source port as well as its token.
 */
#include "umi_voice_audio.h"
static struct {
 uint32_t token, sequence, opcode;
 uint16_t local_port, dsp_port;
 uint8_t service;
 bool waiting, done;
 struct uva_reply reply;
} uva_apr;
static uint32_t uva_session_ports; /* bits for the q6voice ports actually used; late replies still belong here */

/*
 * (3d) The voice services' packets that are no awaited reply (events, late replies): kept in a small ring by the
 * link thread, logged by the voice worker (umi_voice_apr_events_log) -- the DSP may be saying why a call is silent.
 */
static struct {
 uint32_t opcode, word, total;
 uint16_t port, bytes;
 uint8_t service;
} uva_events[16];
static volatile uint32_t uva_events_in, uva_events_out, uva_events_lost;
static void
uva_event_keep(const struct apr_header *h, const uint8_t *p, uint32_t n)
{
 uint32_t in = uva_events_in;
 if (in - __atomic_load_n(&uva_events_out, __ATOMIC_ACQUIRE) >= 16) { uva_events_lost++; return; }
 uva_events[in % 16].opcode = h->opcode; uva_events[in % 16].service = (uint8_t)h->from_service;
 uva_events[in % 16].port = h->from_port; uva_events[in % 16].bytes = (uint16_t)n;
 uva_events[in % 16].word = 0;
 if (n >= 4) memcpy(&uva_events[in % 16].word, p, 4);
 __atomic_store_n(&uva_events_in, in + 1, __ATOMIC_RELEASE);
}
void
umi_voice_apr_events_log(void)
{
 uint32_t out = uva_events_out, in = __atomic_load_n(&uva_events_in, __ATOMIC_ACQUIRE);
 if (in == out) { tell("voice-audio: diag dsp-events none (lost %u)\n", uva_events_lost); return; }
 for (; out != in; out++) {
  tell("voice-audio: diag dsp-event svc=%u op=0x%x port=%u bytes=%u w0=0x%x\n", uva_events[out % 16].service,
      uva_events[out % 16].opcode, uva_events[out % 16].port, uva_events[out % 16].bytes, uva_events[out % 16].word);
 }
 __atomic_store_n(&uva_events_out, out, __ATOMIC_RELEASE);
 if (uva_events_lost) tell("voice-audio: diag dsp-events lost=%u\n", uva_events_lost);
}

static bool
uva_apr_input(const struct apr_header *h, const uint8_t *p, uint32_t n)
{
 if (!voice_enabled()) return false; /* (issue #7: voice_audio absent or 0 -- every packet goes on as before) */
 bool ours = h->to_port == UVA_MAILBOX_PORT || (h->to_port < 8 &&
     (__atomic_load_n(&uva_session_ports, __ATOMIC_ACQUIRE) & (1u << h->to_port)));
 if (h->from_service < 9 || h->from_service > 11 || h->from_domain != APR_DOMAIN_ADSP ||
     h->to_service != h->from_service || h->to_domain != APR_DOMAIN_APPS || !ours) {
  /* (3d) a voice service's packet to another port or service: noted, still passed on as before */
  if (h->from_service >= 9 && h->from_service <= 11 && h->from_domain == APR_DOMAIN_ADSP) uva_event_keep(h, p, n);
  return false;
 }
 /* Consume late replies/events here, never route voice into the media handlers. */
 if (!__atomic_load_n(&uva_apr.waiting, __ATOMIC_ACQUIRE) || h->token != uva_apr.token ||
     h->from_service != uva_apr.service || h->to_port != uva_apr.local_port) { uva_event_keep(h, p, n); return true; }
 bool create = uva_apr.opcode == 0x110ff || uva_apr.opcode == 0x11140 ||
     uva_apr.opcode == 0x112bf || uva_apr.opcode == 0x13169;
 if (!create && h->from_port != uva_apr.dsp_port) { uva_event_keep(h, p, n); return true; }
 if (h->opcode == APR_BASIC_RSP_RESULT) {
  uint32_t words[2];
  if (n != sizeof(words)) uva_apr.reply.result = UINT32_MAX;
  else {
   memcpy(words, p, sizeof(words));
   if (words[0] != uva_apr.opcode) return true;
   /* GET success is only acceptance; the version response completes it. */
   if (uva_apr.opcode == 0x11378 && !words[1]) return true;
   uva_apr.reply.result = words[1];
   if (create && !words[1] && !h->from_port) uva_apr.reply.result = UINT32_MAX;
  }
 } else if (uva_apr.opcode == 0x11378 && h->opcode == 0x11379) {
  if (!n || n > 31 || p[n - 1] != 0) uva_apr.reply.result = UINT32_MAX;
  else { memcpy(uva_apr.reply.data, p, n); uva_apr.reply.bytes = n; uva_apr.reply.result = 0; }
 } else return true; /* APR_RSP_ACCEPTED is not completion. */
 uva_apr.reply.port = h->from_port;
 __atomic_store_n(&uva_apr.done, true, __ATOMIC_RELEASE);
 return true;
}

int
umi_voice_apr(uint8_t service, uint16_t local_port, uint16_t dsp_port, uint32_t opcode, const void *data, uint32_t bytes, struct uva_reply *reply)
{
 struct { struct apr_header h; uint8_t data[192]; } packet;
 bzero(&packet, sizeof(packet));
 packet.h.field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD, sizeof(struct apr_header));
 packet.h.size = (uint16_t)(sizeof(packet.h) + bytes);
 packet.h.from_service = packet.h.to_service = service;
 packet.h.from_domain = APR_DOMAIN_APPS; packet.h.to_domain = APR_DOMAIN_ADSP;
 packet.h.from_port = local_port; packet.h.to_port = dsp_port; packet.h.opcode = opcode;
 if (bytes > sizeof(packet.data)) return EMSGSIZE;
 if (bytes) memcpy(packet.data, data, bytes);
 int error = ENXIO;
 lck_mtx_lock(&apr_lock);
 bzero(&uva_apr.reply, sizeof(uva_apr.reply)); uva_apr.reply.result = UINT32_MAX;
 if (!audio_up || !glink.channel[CHANNEL_APR].open) goto out;
 packet.h.token = uva_apr.token = 0x76000000u | (++uva_apr.sequence & 0xffffffu);
 uva_apr.service = service; uva_apr.local_port = local_port; uva_apr.dsp_port = dsp_port; uva_apr.opcode = opcode;
 if (local_port < 8) __atomic_fetch_or(&uva_session_ports, 1u << local_port, __ATOMIC_RELEASE);
 uva_apr.done = false;
 __atomic_store_n(&uva_apr.waiting, true, __ATOMIC_RELEASE);
 tell("voice-audio: apr send svc=%u op=0x%x bytes=%u src=0x%x dst=0x%x\n", service, opcode, bytes, local_port, dsp_port);
 error = glink_send(&glink.channel[CHANNEL_APR], &packet, packet.h.size);
 if (!error) {
  error = ETIMEDOUT;
  for (unsigned ms = 0; ms < 500; ms++) {
   if (__atomic_load_n(&uva_apr.done, __ATOMIC_ACQUIRE)) {
    error = uva_apr.reply.result == UINT32_MAX ? EPROTO : uva_apr.reply.result ? EIO : 0;
    break;
   }
   sleep_ms(1);
  }
 }
 __atomic_store_n(&uva_apr.waiting, false, __ATOMIC_RELEASE);
out:
 *reply = uva_apr.reply;
 tell("voice-audio: apr result svc=%u op=0x%x rc=%d dsp=%u handle=%u\n",
     service, opcode, error, reply->result, reply->port);
 lck_mtx_unlock(&apr_lock);
 return error;
}

int
umi_voice_mailbox_config(uint64_t adsp, uint64_t pcie, uint32_t *dsp_result)
{
 uint32_t words[5] = { (uint32_t)adsp, (uint32_t)(adsp >> 32), (uint32_t)pcie, (uint32_t)(pcie >> 32), UVA_MAILBOX_BYTES };
 struct uva_reply reply;
 int error = umi_voice_apr(9, UVA_MAILBOX_PORT, 0, UVA_MAILBOX_COMMAND, words, sizeof(words), &reply);
 *dsp_result = reply.result;
 return error;
}
