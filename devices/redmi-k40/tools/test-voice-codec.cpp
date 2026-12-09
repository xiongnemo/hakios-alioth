/* Host test of the independent QMI speech-codec observer. No modem or radio commands. */
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include "../overlays/xnu/files/bsd/dev/coachz_bb_data.h"

static uint32_t now;
static uint32_t bb_now_ms() { return now; }
#define VOICE_LOG(...) ((void)0)
#ifndef __printflike
#define __printflike(f,a) __attribute__((format(printf,f,a)))
#endif
static int voice_scalar(const uint8_t *p, uint32_t n, uint32_t type, uint32_t bytes)
{
    uint32_t len = 0;
    const uint8_t *v = cbd_find(p, n, type, &len);
    if (!v || len != bytes) return -1;
    return bytes == 1 ? v[0] : bytes == 2 ? cbd_rd16(v) : (int)cbd_rd32(v);
}
#include "../overlays/xnu/files/bsd/dev/alioth_voice_codec.inc"

static std::string log_text;
extern "C" void loader_log_putc(char c) { log_text += c; }
static uint8_t req[VOICE_CODEC_REG_BYTES];
static uint32_t node, port;
static bool release;
static unsigned poll(bool active = true) { return codec_poll(active, req, &node, &port, &release); }

static void reply(uint32_t server, uint16_t txn, uint16_t result, uint16_t error)
{
    uint8_t rsp[] = {2,0,0,3,0,7,0, 2,4,0,0,0,0,0};
    cbd_wr16(rsp + 1, txn);
    cbd_wr16(rsp + 10, result);
    cbd_wr16(rsp + 12, error);
    codec_receive(node, server, rsp, sizeof(rsp));
}

int main()
{
    codec_host_server(3, 15);
    assert(poll() == 0 && !release);
    voice_codec_enabled = true;
    assert(poll() == 0);                       // host has not used a VOICE server
    codec_host_server(3, 15);
    assert(poll(false) == 0 && !release);
    assert(poll() == sizeof(req) && node == 3 && port == 15 && !release);
    assert(req[0] == 0 && cbd_rd16(req + 3) == 3 && cbd_sdu_ok(req, sizeof(req)));
    assert(voice_scalar(req, sizeof(req), 0x13, 1) == 0 && voice_scalar(req, sizeof(req), 0x15, 1) == 1);
    uint16_t old_txn = cbd_rd16(req + 1);
    reply(16, old_txn, 0, 0);
    assert(codec_client.state == codec_client.pending);
    now += 5000;
    assert(poll() == sizeof(req) && codec_client.txn != old_txn);
    reply(15, old_txn, 0, 0);                   // delayed ACK for the first attempt
    assert(codec_client.state == codec_client.pending);
    now += 5000;
    assert(poll() == 0 && codec_client.state == codec_client.timed_out && codec_client.attempts == 2);
    reply(15, codec_client.txn, 0, 0);
    assert(codec_client.state == codec_client.subscribed && poll() == 0);

    uint8_t attrs[] = {4,1,0,0x2e,0,13,0, 0x1b,10,0, 1,1,3,0,0,0,0,0,0,0};
    uint8_t call[] = {1,3,0,1,3,0,0};
    codec_call_status(attrs, sizeof(attrs), call);
    uint32_t count = codec_history_count;
    codec_call_status(attrs, sizeof(attrs), call);
    assert(codec_history_count == count);       // same status delivered to two real QMUX clients
    uint8_t speech[] = {4,1,0,0x53,0,25,0, 0x10,4,0,2,0,0,0, 0x11,4,0,7,0,0,0,
                        0x12,4,0,0x80,0x3e,0,0, 0x13,1,0,1};
    codec_receive(4, port, speech, sizeof(speech));
    assert(codec_client.indications == 0);
    codec_receive(node, port, speech, sizeof(speech));
    call[1] = 9;
    codec_call_status(attrs, sizeof(attrs), call);
    call[1] = 3;                               // new call, same ID; its attributes are absent
    codec_call_status(speech, sizeof(speech), call);
    uint8_t short_speech[] = {4,2,0,0x53,0,7,0, 0x11,4,0,6,0,0,0};
    codec_receive(node, port, short_speech, sizeof(short_speech));
    umi_voice_codec_replay();
    assert(log_text.find("observer=subscribed indications=2") != std::string::npos);
    assert(log_text.find("state=3 type=0 dir=1 RAT=3 txrx=3") != std::string::npos);
    auto end = log_text.find("id=1 state=9");
    assert(end != std::string::npos && log_text.find("state=3 type=0 dir=1 RAT=3 txrx=-1", end) != std::string::npos);
    assert(log_text.find("id=1 network=2 codec=7 encoder-Hz=16000") != std::string::npos);
    assert(log_text.find("id=-1 network=-1 codec=6 encoder-Hz=-1", end) != std::string::npos);

    codec_host_server(3, 27);
    assert(poll() == sizeof(req) && release && port == 27);
    reply(15, codec_client.txn, 0, 0);
    assert(codec_client.state == codec_client.pending);
    reply(27, codec_client.txn, 1, 5);
    now += 10000;
    assert(poll() == 0 && !release && codec_client.state == codec_client.refused);
    assert(poll(false) == 0 && release && poll(false) == 0 && !release);
    codec_host_server(3, 27);
    assert(poll() == sizeof(req));
    codec_forget(false);                        // physical reset; never release the old port on the new link
    assert(poll() == 0 && !release);
    puts("voice codec: wire request, source/txn matching, two calls, absent metadata, retries and reset passed");
}
