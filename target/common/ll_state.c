#define _GNU_SOURCE
#include "lifeline.h"
#include "ll_common.h"

#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LL_STATE_SHM "/lifeline_state"

ll_state_t *ll_state_open(int create)
{
    int fd = shm_open(LL_STATE_SHM, create ? (O_RDWR | O_CREAT) : O_RDWR, 0666);
    if (fd == -1)
        return NULL;
    if (create && ftruncate(fd, sizeof(ll_state_t)) == -1) {
        close(fd);
        return NULL;
    }
    void *p = mmap(NULL, sizeof(ll_state_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return NULL;
    ll_state_t *st = p;
    if (create && (st->magic != LL_STATE_MAGIC || st->version != LL_STATE_VERSION)) {
        memset(st, 0, sizeof(*st));
        st->version = LL_STATE_VERSION;
        st->boot_ns = ll_now_ns();
        __atomic_store_n(&st->magic, LL_STATE_MAGIC, __ATOMIC_RELEASE);
    }
    if (!create && st->magic != LL_STATE_MAGIC) {
        munmap(p, sizeof(ll_state_t));
        return NULL;
    }
    return st;
}

void ll_state_push_cycle(ll_state_t *st, const ll_cycle_t *c)
{
    uint64_t h = st->cycle_head;
    st->cycles[h % LL_CYCLES] = *c;
    __atomic_store_n(&st->cycle_head, h + 1, __ATOMIC_RELEASE);
}
