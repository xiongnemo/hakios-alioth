/*
 * WPA2 with a passphrase, as a station sees it: the key a name and a passphrase make, and the
 * four-way handshake in which an access point and a station prove that key to each other and
 * arrive at the keys their frames are ciphered with (IEEE 802.11-2020, 12.7; RSN, AKM "PSK",
 * key descriptor version 2: HMAC-SHA1 and the AES key wrap). lx_wpa.c is the arithmetic and
 * nothing else -- no radio, no kernel --, so that it runs on the machine the kernel is built on
 * (tools/wpa-test) as it runs in the kernel.
 */
#ifndef _LX_WPA_H_
#define _LX_WPA_H_

/* The key ("PMK") of a network's name and passphrase: 32 bytes. Slow on purpose: 8192 rounds of HMAC-SHA1. */
void lx_wpa_pmk(const unsigned char *passphrase, unsigned passphrase_length, const unsigned char *name, unsigned name_length,
    unsigned char pmk[32]);

struct lx_wpa {
	unsigned char pmk[32];
	unsigned char own[6], peer[6];		/* the station's address and the access point's */
	unsigned char own_nonce[32];		/* 32 bytes nobody can guess, fresh for every handshake */
	const unsigned char *rsn;		/* the station's RSN element as its association request had it ... */
	unsigned rsn_length;			/* ... which goes into message 2 */
	/*
	 * (2026-12-06, W8) boot-arg wifi_wpa_strict=MASK as lx_80211.c read it for this join (LX_WPA_STRICT_...), and the
	 * access point's RSN element as its beacons (or its answer to our probe) had it, which its message 3 must repeat
	 */
	unsigned strict;
	unsigned char target_rsn[2 + 255];
	unsigned target_rsn_length;		/* (0: none known) */
	/* from here on: lx_wpa.c's */
	unsigned char peer_nonce[32];		/* (strict: the access point's nonce of the keys proven) */
	unsigned char kck[16], kek[16];		/* the keys the handshake's own messages are signed and ciphered with */
	unsigned pairwise_length;			/* 16 for CCMP, 32 for TKIP */
	unsigned descriptor_version;		/* 2: HMAC-SHA1/AES wrap; 1: HMAC-MD5/RC4 */
	unsigned char replay[8];		/* the counter of the last message accepted */
	int answered;				/* (strict) a message 1 has been answered */
	int have_keys, replay_known;		/* (strict: message 3 has proven the keys); a signed message has been accepted */
	/* what comes out of it */
	unsigned char pairwise[32];		/* temporal key, and TKIP's two MIC keys when present */
	unsigned char group[32];		/* the key the access point sends to everybody with ("GTK") ... */
	unsigned group_length, group_index;	/* ... its length, and its number (1 to 3) */
	unsigned char group_counter[8];		/* ... and the packet number its frames have got to ("RSC") */
};

/*
 * What a message of the handshake (an EAPOL frame: what follows the Ethernet header of a frame
 * of type 0x888e) calls for. `reply` has room for LX_WPA_REPLY_MOST bytes.
 */
#define LX_WPA_REPLY_MOST	256
enum {
	LX_WPA_REFUSED = -2,		/* (strict 2) message 3, signed, but the access point is not what its beacons said: leave */
	LX_WPA_BAD = -1,		/* not a message that can be answered: *why says what was wrong with it */
	LX_WPA_NOTHING = 0,		/* not for us to answer (not a key message) */
	LX_WPA_ANSWER = 1,		/* message 1: send the reply (message 2) */
	LX_WPA_KEYS = 2,		/* message 3: send the reply (message 4), then both keys are to be used */
	LX_WPA_GROUP = 3,		/* a new group key later on: send the reply, then use the new group key */
	LX_WPA_AGAIN = 4,		/* (strict 1) a group message with nothing new: send the reply, nothing else */
};

/*
 * (2026-12-06, W8) The bits of boot-arg wifi_wpa_strict (default 0: none, as before); lx_80211.c reads it at each join.
 *   1   the four-way handshake keeps keys only from a message 3 that passed every check (the keys of a message 1 sign our
 *       message 2 and are then forgotten -- the standard's temporary PTK), a group key sent again is answered and not
 *       installed again (its packet counter not set back), and what held keys is wiped where it cannot be left out
 *   2   message 3's RSN element must be, byte for byte, the one of the access point's beacons: else the join is given up
 *   4   (lx_80211.c) frames failing the radio's checksum dropped; once the keys are set, data frames the driver did not
 *       decipher dropped (counted whether or not, in lx_station_say()'s line)
 *   8   (lx_80211.c) an authentication answer counts only while authentication is waited for, an association response
 *       only while that is, and only the first
 *   16  (lx_80211.c) a renewed group key is copied under the lock as it came, and one under the old key's number replaces
 *       it (the old one disabled first) instead of being disabled with it
 *   32  (lx_80211.c) error paths: the radio stopped and the interface's memory freed when the interface cannot be added;
 *       a channel context not given to the driver not taken back from it
 * from oosexgang/hakios-xnu-kernel common 90ba7305 (1, 2, 4), 027b5563 (8, 32), 0e04210d and 6f242b55 (16)
 */
#define LX_WPA_STRICT_HANDSHAKE	1u
#define LX_WPA_STRICT_RSN	2u
#define LX_WPA_STRICT_FRAMES	4u
#define LX_WPA_STRICT_ANSWERS	8u
#define LX_WPA_STRICT_REKEY	16u
#define LX_WPA_STRICT_ERRORS	32u
int lx_wpa_message(struct lx_wpa *wpa, const unsigned char *message, unsigned length, unsigned char *reply,
    unsigned *reply_length, const char **why);

#endif
