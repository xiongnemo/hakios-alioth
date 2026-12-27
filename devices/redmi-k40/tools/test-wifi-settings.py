#!/usr/bin/env python3
"""Run the actual K40 station queue and Apple80211 ioctls against a fake radio.

No SDK, firmware or phone required. Kernel sleeps yield to the deterministic
test scheduler; radio hooks inject Settings actions while a join is in flight.
This tests the control path, not RF, wifid, DHCP or the Settings UI itself.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile

DEVICE = Path(__file__).resolve().parents[1]
FILES = DEVICE / 'overlays/xnu/files'

PRELUDE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <setjmp.h>
#include <sys/types.h>
#ifndef EAUTH
#define EAUTH 80
#endif
#define KERNEL 1
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define Z_WAITOK 1
#define Z_ZERO 2
#define LCK_SLEEP_DEFAULT 0
#define THREAD_UNINT 0
#define KERN_SUCCESS 0
#define NSEC_PER_MSEC 1000000ull
#ifndef USER_ADDR_NULL
#define USER_ADDR_NULL 0
#endif
#define KEV_VENDOR_APPLE 1
#define KEV_IEEE80211_CLASS 6
#ifndef __DECONST
#define __DECONST(t,p) ((t)(uintptr_t)(p))
#endif
#undef __printflike
#define __printflike(a,b)
#define LCK_GRP_DECLARE(n,s) int n __attribute__((unused))
#define LCK_MTX_DECLARE(n,g) int n
typedef int errno_t;
#ifndef __APPLE__
typedef uintptr_t user_addr_t;
#endif
typedef void *event_t;
typedef int thread_t;
typedef int wait_result_t;
static jmp_buf idle;
static uint64_t now;
static unsigned events[64];
static int quiet_printf(const char *format, ...) {(void)format; return 0;}
#define printf quiet_printf
static void hakios_wifi_tell(const char *format, ...) {(void)format;}
static void hakios_tl(const char *format, ...) {(void)format;}
static void *kalloc_data(size_t n, int flags) {return flags & Z_ZERO ? calloc(1,n) : malloc(n);}
static void kfree_data(void *p, size_t n) {(void)n; free(p);}
static void lck_mtx_lock(int *m) {assert(!*m); *m=1;}
static void lck_mtx_unlock(int *m) {assert(*m); *m=0;}
static void lck_mtx_sleep(int *m,int a,event_t e,int b) {(void)a;(void)e;(void)b;*m=0;longjmp(idle,1);}
static void lck_mtx_sleep_deadline(int *m,int a,event_t e,int b,uint64_t d) {(void)d;lck_mtx_sleep(m,a,e,b);}
static void thread_wakeup(event_t e) {(void)e;}
static int kernel_thread_start(void (*f)(void *,wait_result_t),void *p,thread_t *t) {(void)f;(void)p;*t=1;return 0;}
void thread_set_thread_name(thread_t t,const char *n) {(void)t;(void)n;}
static void thread_deallocate(thread_t t) {(void)t;}
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *v) {*v=n;}
/* Drive the delayed signal report without a wall clock. */
#define NSEC_PER_SEC 1000000000ull
typedef void *thread_call_t;
typedef void *thread_call_param_t;
static uint64_t signal_deadline;
static void (*signal_tick)(thread_call_param_t,thread_call_param_t);
static thread_call_t thread_call_allocate(void (*f)(thread_call_param_t,thread_call_param_t),thread_call_param_t p) {
 assert(!p&&!signal_tick);signal_tick=f;return &signal_deadline;
}
static bool thread_call_enter_delayed(thread_call_t c,uint64_t d) {
 assert(c==&signal_deadline);signal_deadline=d;return false;
}
static void clock_interval_to_deadline(uint32_t n,uint64_t scale,uint64_t *d) {*d=now+n*scale;}
static uint64_t mach_absolute_time(void) {return now;}
static bool PE_parse_boot_argn(const char *n,void *v,int size) {(void)n;(void)v;(void)size;return false;}
static int copyin(user_addr_t p,void *v,size_t n) {if(!p)return EFAULT;memcpy(v,(void *)p,n);return 0;}
static int copyout(const void *v,user_addr_t p,size_t n) {if(!p)return EFAULT;memcpy((void *)p,v,n);return 0;}
#define memset_s mock_memset_s
static int mock_memset_s(void *p,size_t n,int v,size_t count) {assert(count<=n);memset(p,v,count);return 0;}
static void proc_selfname(char *s,size_t n) {snprintf(s,n,"wifi-test");}
/* (12-07) wifi_set_root (the W8 review fixes): who is asking -- the test runs as root, its parent launchd */
struct proc {int pid;};
typedef struct proc *proc_t;
#define PROC_NULL ((proc_t)0)
typedef struct vnode *vnode_t;
#define NULLVP ((vnode_t)0)
typedef struct test_cred {int uid;} *kauth_cred_t;
static struct proc test_self = {1234};
static struct test_cred test_root = {0};
struct proc *current_proc(void) {return &test_self;}
static int proc_selfpid(void) {return test_self.pid;}
static int proc_ppid(proc_t p) {(void)p;return 1;}
static proc_t proc_find(int pid) {(void)pid;return PROC_NULL;}
static int proc_rele(proc_t p) {(void)p;return 0;}
static vnode_t proc_getexecutablevnode(proc_t p) {(void)p;return NULLVP;}
static int vn_getpath(vnode_t v,char *path,int *len) {(void)v;(void)path;(void)len;return EINVAL;}
static int vnode_put(vnode_t v) {(void)v;return 0;}
static kauth_cred_t kauth_cred_get(void) {return &test_root;}
static int kauth_cred_getuid(kauth_cred_t c) {return c->uid;}
static int kauth_cred_getruid(kauth_cred_t c) {return c->uid;}
static int kauth_cred_issuser(kauth_cred_t c) {return c->uid==0;}
#define strlcat mock_strlcat
static size_t mock_strlcat(char *d,const char *s,size_t n) {
 size_t a=strnlen(d,n),b=strlen(s);if(a<n){size_t k=b<n-a-1?b:n-a-1;memcpy(d+a,s,k);d[a+k]=0;}return a+b;
}
struct kev_msg {unsigned vendor_code,kev_class,kev_subclass,event_code;struct {unsigned data_length;void *data_ptr;} dv[5];};
static int kev_post_msg(struct kev_msg *m) {assert(m->event_code<64);events[m->event_code]++;return 0;}
'''

TESTS = r'''
static struct hakios_sta_state radio;
static struct hakios_sta_join next_join;
static unsigned join_calls, scan_calls;
static int join_error, scan_error, during_join;
static int radio_power(bool on) {memset(&radio,0,sizeof(radio));radio.phase=on?HAKIOS_STA_IDLE:HAKIOS_STA_OFF;return 0;}
static void radio_state(struct hakios_sta_state *s) {*s=radio;}
static int radio_leave(void) {radio.phase=HAKIOS_STA_IDLE;return 0;}
static int radio_join(const struct hakios_sta_join *j) {
 join_calls++;
 radio.phase=join_error?HAKIOS_STA_IDLE:HAKIOS_STA_JOINED;
 memcpy(radio.bss.ssid,j->ssid,j->ssid_length);radio.bss.ssid_length=j->ssid_length;
 radio.bss.capability=j->security==HAKIOS_STA_OPEN?0:0x10;
 radio.auth_upper=j->auth_upper;
 if(during_join==1){during_join=0;assert(hakios_sta_ask_join(&next_join)==0);}
 if(during_join==2){during_join=0;assert(hakios_sta_ask_power(false)==0);}
 if(during_join==3){during_join=0;assert(hakios_sta_ask_leave()==0);}
 return join_error;
}
static int radio_scan(const struct hakios_sta_scan *s) {(void)s;scan_calls++;return scan_error;}
static void radio_heard(void (*each)(const struct hakios_sta_bss *,void *),void *p) {
 struct hakios_sta_bss b={.ssid_length=1,.ssid={'N'},.frequency=5180,.rssi=-40};
 each(&b,p);
 /* A reader during publication must still see the complete previous scan. */
 struct hakios_sta_bss old;assert(hakios_sta_heard(0,&old));assert(old.ssid[0]=='O');
 b.ssid[0]='M';each(&b,p);
}
static unsigned radio_channels(struct hakios_sta_channel *c,unsigned n) {assert(n);c[0].frequency=5180;return 1;}
static const struct hakios_sta_ops fake_ops={.power=radio_power,.scan=radio_scan,.heard=radio_heard,
 .join=radio_join,.leave=radio_leave,.state=radio_state,.channels=radio_channels};
static void drain(void) {if(!setjmp(idle))sta_runs(NULL,0);}
static struct hakios_sta_join network(char name) {
 struct hakios_sta_join j={.ssid_length=1,.ssid={name},.security=HAKIOS_STA_WPA2_PSK,
 .auth_upper=8,.passphrase_length=8,.passphrase={'t','e','s','t','p','a','s','s'}};return j;
}
static void reset(void) {
 sta_ops=&fake_ops;sta_on=true;sta_calls=false;sta_reads=0;
 asked_power=asked_scan=asked_join=asked_leave=asked_join_report=false;
 memset(&standing,0,sizeof(standing));memset(&fallback,0,sizeof(fallback));
 memset(standings,0,sizeof(standings));memset(&asked_join_what,0,sizeof(asked_join_what));
 standing_count=standing_index=0;retry_at=retry_count=0;retry_blocked=false;retry_checked=true;
 join_calls=scan_calls=0;join_error=scan_error=during_join=0;intent=now=0;
 memset(&radio,0,sizeof(radio));memset(events,0,sizeof(events));
 join_result=result_next=0;join_pending=assoc_told=false;heard_count=0;
}
static int ioctl_request(bool write,int type,void *data,unsigned size,int *value) {
 struct apple80211req r={.req_if_name="en0",.req_type=type,.req_data=(uintptr_t)data,.req_len=size};
 int e=hakios_apple80211_ioctl(write?SIOCSA80211:SIOCGA80211,&r);if(value)*value=r.req_val;return e;
}
static void select_network(char name) {
 struct apple80211_assoc a={.version=1,.mode=1,.auth_lower=1,.auth_upper=8,.ssid_length=1,.ssid={name},
 .key_length=8,.key_cipher=CIPHER_PASSPHRASE,.key={'t','e','s','t','p','a','s','s'}};
 assert(ioctl_request(true,20,&a,sizeof(a),NULL)==0);
}
int main(void) {
 heard=calloc(HEARD_MOST,sizeof(*heard));scanned=calloc(HEARD_MOST,sizeof(*scanned));assert(heard&&scanned);
 /* Settings selection becomes the reconnect target, replacing boot-file choices. */
 reset();struct hakios_sta_join boot[2]={network('A'),network('B')};
 assert(hakios_sta_ask_join_standing_list(boot,2)==0);drain();assert(standing_count==2);
 select_network('C');drain();assert(standing.ssid[0]=='C'&&standing_count==0&&join_result==1);
 hakios_sta_lost(ECONNRESET);assert(retry_at);now=retry_at;drain();assert(join_calls==3&&standing.ssid[0]=='C');
 unsigned reports=events[EVENT_ASSOC_DONE];assert(hakios_sta_ask_power(false)==0);drain();
 assert(hakios_sta_ask_power(true)==0);drain();assert(standing.ssid[0]=='C'&&radio.phase==HAKIOS_STA_JOINED);
 assert(events[EVENT_ASSOC_DONE]==reports);
 /* Wrong password remains the result of the user request, even after fallback succeeds. */
 select_network('D');join_error=EAUTH;
 /* Fault-inject the user attempt, then let the queued fallback succeed. */
 test_fail_left=1;join_error=0;drain();assert(join_result==9&&standing.ssid[0]=='C'&&radio.phase==HAKIOS_STA_JOINED);
 select_network('D');join_error=EAUTH;drain();assert(join_result==21);join_error=0;
 now=retry_at;drain();assert(join_result==21&&standing.ssid[0]=='C');
 /* A newer selection queued during a slow join wins; the old result isn't reported. */
 reset();next_join=network('B');select_network('A');during_join=1;drain();
 assert(join_calls==2&&standing.ssid[0]=='B'&&events[EVENT_ASSOC_DONE]==1);
 reset();select_network('A');during_join=2;drain();
 assert(!sta_on&&!standing.ssid_length&&!retry_at&&!events[EVENT_ASSOC_DONE]);
 reset();select_network('A');during_join=3;drain();assert(!standing.ssid_length&&!retry_at&&!events[EVENT_ASSOC_DONE]);
 /* Leaving/forgetting cannot resurrect the old standing network after off/on. */
 reset();select_network('A');drain();assert(hakios_sta_ask_leave()==0);drain();
 assert(hakios_sta_ask_power(false)==0);drain();assert(hakios_sta_ask_power(true)==0);drain();assert(join_calls==1);
 /* Scan readers see an old complete list until a new complete list is published. */
 reset();heard_count=1;heard[0]=(struct hakios_sta_bss){.ssid_length=1,.ssid={'O'}};
 struct apple80211_scan_request s={.version=1,.scan_type=1};
 assert(ioctl_request(true,10,&s,sizeof(s),NULL)==0);drain();assert(heard_count==2&&heard[0].ssid[0]=='N');
 struct apple80211_scan_result b={.elements_length=1024};
 assert(ioctl_request(false,11,&b,sizeof(b),NULL)==0&&b.ssid[0]=='N');
 assert(ioctl_request(false,11,&b,sizeof(b),NULL)==0&&b.ssid[0]=='M');
 assert(ioctl_request(false,11,&b,sizeof(b),NULL)==EIO);
 scan_error=ETIMEDOUT;assert(ioctl_request(true,10,&s,sizeof(s),NULL)==0);drain();assert(heard_count==2);
 s.ssid_length=33;assert(ioctl_request(true,10,&s,sizeof(s),NULL)==EINVAL);
 s.ssid_length=0;s.channel_count=401;assert(ioctl_request(true,10,&s,sizeof(s),NULL)==EINVAL);
 /* Open networks aren't reported to wifid as WPA2; missing WPA2 passwords aren't open joins. */
 struct apple80211_assoc a={.ssid_length=1,.ssid={'O'},.auth_upper=0};
 assert(ioctl_request(true,20,&a,sizeof(a),NULL)==0);drain();
 struct {uint32_t version,lower,upper,extended;} auth;
 assert(ioctl_request(false,2,&auth,sizeof(auth),NULL)==0&&auth.upper==0);
 a.auth_upper=8;assert(ioctl_request(true,20,&a,sizeof(a),NULL)==EINVAL);
 a.key_cipher=CIPHER_PMK;a.key_length=32;memset(a.key,1,32);
 assert(ioctl_request(true,20,&a,sizeof(a),NULL)==0);drain();assert(standing.security==HAKIOS_STA_WPA2_PSK);
 assert(ioctl_request(true,10,NULL,sizeof(s),NULL)==EFAULT);
 /* Properties are acknowledged and country codes round-trip without altering the radio. */
 reset();uint8_t code[8]={1,0,0,0,'0','0',' ',0},got[3]={0};
 assert(ioctl_request(true,383,NULL,0,NULL)==0);
 assert(ioctl_request(false,51,got,sizeof(got),NULL)==EOPNOTSUPP);
 assert(ioctl_request(true,51,code,7,NULL)==EINVAL);
 assert(ioctl_request(true,51,code,sizeof(code),NULL)==0);
 assert(ioctl_request(false,51,got,sizeof(got),NULL)==0&&!memcmp(got,code+4,3));
 code[4]='?';assert(ioctl_request(true,51,code,sizeof(code),NULL)==EINVAL);
 /* Link-up reports RSSI immediately and periodic updates require a joined network. */
 radio.phase=HAKIOS_STA_JOINED;radio.bss.rssi=-54;hakios_apple80211_event(HAKIOS_STA_LINK,1);
 assert(events[EVENT_RSSI_CHANGED]==1&&signal_tick&&signal_deadline==5*NSEC_PER_SEC);
 now=signal_deadline;signal_tick(NULL,NULL);
 assert(events[EVENT_RSSI_CHANGED]==2&&signal_deadline==now+5*NSEC_PER_SEC);
 radio.phase=HAKIOS_STA_IDLE;now=signal_deadline;signal_tick(NULL,NULL);
 assert(events[EVENT_RSSI_CHANGED]==2);
 /* Background enterprise associations still complete/clear their early notification. */
 reset();hakios_apple80211_event(HAKIOS_STA_ASSOCIATED,0);
 assert(assoc_told&&join_result==1&&events[EVENT_ASSOC_DONE]==1);
 hakios_apple80211_event(HAKIOS_STA_JOIN_DONE,EAUTH);
 assert(!assoc_told&&events[EVENT_ASSOC_DONE]==1&&events[EVENT_LINK_CHANGED]==1);
 reset();select_network('A');assert(join_pending);
 assert(ioctl_request(true,22,NULL,0,NULL)==0);assert(!join_pending);drain();assert(!join_calls);
 reset();select_network('A');struct {uint32_t version,radios,state[4];} off={.version=1,.radios=1};
 assert(ioctl_request(true,19,&off,sizeof(off),NULL)==0);assert(!join_pending);drain();assert(!join_calls);
 free(heard);free(scanned);puts("PASS: K40 Wi-Fi Settings control-path regressions");return 0;
}
'''


def without_includes(path):
    return re.sub(r'^#include .*\n', '', path.read_text(), flags=re.M)


with tempfile.TemporaryDirectory(prefix='alioth-wifi-') as tmp:
    source = Path(tmp) / 'wifi.c'
    source.write_text(PRELUDE + (FILES / 'bsd/sys/hakios.sta.h').read_text() +
                      without_includes(FILES / 'bsd/dev/hakios.sta.c') +
                      without_includes(FILES / 'bsd/dev/hakios.apple80211.c') + TESTS)
    binary = Path(tmp) / 'wifi-test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-function', '-Wno-format', '-fsanitize=address,undefined', '-g',
                    str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

    # Execute the assembly script's actual payload builder, with tiny synthetic images.
    assembly = (DEVICE / 'kit/assemble.sh').read_text()
    blocks = re.findall(r"<<'EOF'\n(.*?)\nEOF", assembly, flags=re.S)
    # (12-07: the builder takes more arguments now -- issue #5's AW8697 register dump last; a missing one is no trim)
    builder, = [block for block in blocks if 'wifi_setup' in block and 'sys.argv[1:]' in block]
    kernel, root, args, payload = [Path(tmp) / name for name in ('kernel', 'root', 'args', 'payload')]
    kernel.write_bytes(b'test-kernel')
    root.write_bytes(b'test-root')
    args.write_text('wifi=1 wifi_file=1 wifi_file=0')
    for mode, expected in (('settings', b'wifi_file=0'), ('preconfigured', b'wifi_file=1')):
        subprocess.run([os.sys.executable, '-c', builder, str(kernel), str(root), str(args), '',
                        str(payload), '', mode, str(Path(tmp) / 'no-aw8697-reg.txt')], check=True, capture_output=True)
        data = payload.read_bytes()
        assert data.count(b'wifi_file=') == 1 and expected in data
    invalid = subprocess.run(['bash', str(DEVICE / 'kit/assemble.sh')],
                             env=dict(os.environ, WIFI_SETUP='invalid'), capture_output=True)
    assert invalid.returncode == 1 and b'WIFI_SETUP must be' in invalid.stderr
    print('PASS: Settings/preconfigured package payloads and mode validation')
