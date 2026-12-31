/* SPDX-License-Identifier: MIT */
/* Linux libobjc harness. Only the queries and object list are simulated.
 * The setter, encoder end, commit and readback methods come from the driver. */
#include <objc/runtime.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
typedef unsigned long NSUInteger;
typedef struct {
	unsigned long state;
	id *itemsPtr;
	unsigned long *mutationsPtr;
	unsigned long extra[5];
} Iter;
#define RW_ONCE(...) ((void)0)

__attribute__((objc_root_class))
@interface NSObject { Class isa; }
@end
@implementation NSObject
+ (Class)class { return self; }
+ (id)alloc { return class_createInstance(self, 0); }
- (id)init { return self; }
- (id)retain { return self; }
- (void)release {}
- (BOOL)isKindOfClass:(Class)c { return object_getClass(self) == c; }
- (BOOL)respondsToSelector:(SEL)s { return class_respondsToSelector(object_getClass(self), s); }
@end

static BOOL alioth_visibility_pass = YES;
#include "query.inc"
@implementation AliothMetalQuery
@end

struct rwa_device { unsigned serial; };
struct rwa_query { uint64_t result; BOOL ended; };
static struct rwa_device device;
static struct rwa_query queries[6];
static unsigned destroyed;
static struct rwa_query *begin(struct rwa_device *d, unsigned boolean, char *why, size_t n)
{
	return &queries[d->serial++];
}
static int end(struct rwa_query *q, char *why, size_t n) { q->ended = YES; return 0; }
static int result(struct rwa_query *q, unsigned wait, uint64_t *r, char *why, size_t n)
{
	if (!q->ended || !wait) abort();
	*r = q->result;
	return 0;
}
static void destroy(struct rwa_query *q) { destroyed++; }
static struct {
	typeof(begin) *query_begin;
	typeof(end) *query_end;
	typeof(result) *query_result;
	typeof(destroy) *query_destroy;
} mesa = { begin, end, result, destroy };

@interface Buffer : NSObject { @public uint64_t words[8192]; }
@end
@implementation Buffer
- (void *)contents { return words; }
- (NSUInteger)length { return sizeof(words); }
@end

@interface Harness : NSObject {
@public
	id _queue, _work, _recorder, items[32];
	unsigned long itemCount, mutation;
	BOOL _queriesBegun, _ended;
	AliothMetalQuery *_activeQuery;
#include "state.inc"
}
@end
@implementation Harness
- (id)device { return self; }
- (struct rwa_device *)mesaDevice { return &device; }
- (void)recordBlit:(id)item { items[itemCount++] = item; }
- (id)lastObject { return items[itemCount - 1]; }
- (NSUInteger)countByEnumeratingWithState:(Iter *)state objects:(id *)buf count:(NSUInteger)size
{
	if (state->state++) return 0;
	state->itemsPtr = items;
	state->mutationsPtr = &mutation;
	return itemCount;
}
#include "steps.inc"
#include "setter.inc"
- (void)endEncoding
{
#include "end.inc"
}
@end

int main(void)
{
	if (getenv("TEST_VISIBILITY_OFF")) alioth_visibility_pass = NO;
	Harness *h = [Harness alloc];
	Buffer *b = [Buffer alloc];
	h->_queue = h->_work = h->_recorder = h;
	h->_visibility = b;
	memset(b->words, 0xee, sizeof(b->words));
	/* Two passes, with a buffer snapshot between them. The first
	 * splits one offset around an explicit disable. */
	unsigned snapshot;
	for (unsigned i = 0; i < 2; ++i) {
		h->_pass = i + 1;
		[h setVisibilityResultMode:2 offset:0];
		if (!i) {
			[h setVisibilityResultMode:0 offset:0];
			[h setVisibilityResultMode:2 offset:0];
		}
		[h setVisibilityResultMode:2 offset:65528];
		if (!i) [h setVisibilityResultMode:0 offset:0];
		[h endEncoding];
		if (!i) snapshot = h->itemCount;
	}
	static const uint64_t counts[] = {8, 4, 16, 4, 0};
	for (unsigned i = 0; i < 5; ++i) queries[i].result = counts[i];
	uint64_t copy[8192];
	for (unsigned i = 0; i < h->itemCount; ++i) {
		if (i == snapshot) memcpy(copy, b->words, sizeof(copy));
		[h aliothQueryStep:h->items[i]];
	}
	[h aliothQueriesBack:YES];
	unsigned bad = copy[0] != 12 || copy[8191] != 16 || b->words[0] != 4 ||
	               b->words[8191] != 0 || destroyed != 5 || device.serial != 5;
	for (unsigned i = 1; i < 8191; ++i)
		bad |= copy[i] != 0xeeeeeeeeeeeeeeeeull || b->words[i] != copy[i];
	printf("occlusion: snapshot %lu,%lu then %lu,%lu, %u queries released\n",
	       copy[0], copy[8191], b->words[0], b->words[8191], destroyed);
	for (unsigned i = 0; i < h->itemCount; ++i) object_dispose(h->items[i]);
	object_dispose(b);
	object_dispose(h);
	return bad;
}
