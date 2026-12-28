#include <stddef.h>

#include "ipc.h"
#include "errno.h"
#include "heap.h"
#include "mem.h"
#include "pmm.h"
#include "process.h"
#include "vmm.h"

#define MAX_OPS 2048
#define EVENTS_PER_PAGE (PAGE_SIZE / sizeof(struct narc_event))

// something a process asked for that has not finished yet
struct op {
    struct op *next;
    struct op_list *list;
    uint32_t type;
    uint32_t rights;
    struct queue *queue;
    uint64_t context;
    uint64_t buffer;
    uint64_t length;
    struct object *object;
    uint64_t deadline;
};

static struct op ops[MAX_OPS];
static struct op *free_ops;
static int ops_used;
static int ops_free_count;
static struct op_list timers;

static struct op *op_alloc(struct queue *q, uint64_t context) {
    struct op *op = free_ops;
    if (op != NULL) {
        free_ops = op->next;
        ops_free_count--;
    } else {
        op = &ops[ops_used++];
    }
    *op = (struct op){ .queue = q, .context = context };
    q->pending++;
    return op;
}

static void op_free(struct op *op) {
    op->queue = NULL;
    op->next = free_ops;
    free_ops = op;
    ops_free_count++;
}

static void list_append(struct op_list *list, struct op *op) {
    op->list = list;
    op->next = NULL;
    if (list->last != NULL)
        list->last->next = op;
    else
        list->first = op;
    list->last = op;
}

static void list_remove(struct op *op) {
    struct op *prev = NULL;
    for (struct op *o = op->list->first; o != op; o = o->next)
        prev = o;
    if (prev != NULL)
        prev->next = op->next;
    else
        op->list->first = op->next;
    if (op->list->last == op)
        op->list->last = prev;
    op->list = NULL;
}

static struct narc_ring *ring_of(struct queue *q) {
    return vmm_phys_to_virt(q->memory->phys[0]);
}

bool ipc_queue_empty(struct queue *q) {
    return __atomic_load_n(&ring_of(q)->tail, __ATOMIC_ACQUIRE) == q->head;
}

// every op keeps a free entry for its event so posting one never fails
static int64_t reserve(struct queue *q, uint64_t count) {
    uint32_t unread = q->head - __atomic_load_n(&ring_of(q)->tail, __ATOMIC_ACQUIRE);
    if (unread > q->entries)
        return -EINVAL;
    if (unread + q->pending + count > q->entries || MAX_OPS - ops_used + ops_free_count < (int)count)
        return -EAGAIN;
    return 0;
}

// the op is already off its list
static void op_finish(struct op *op, int64_t result, int64_t handle) {
    struct queue *q = op->queue;
    if (op->object != NULL)
        object_put(op->object);

    uint32_t index = q->head & (q->entries - 1);
    struct narc_event *page = vmm_phys_to_virt(q->memory->phys[1 + index / EVENTS_PER_PAGE]);
    page[index % EVENTS_PER_PAGE] = (struct narc_event){ op->context, result, handle, 0 };
    __atomic_store_n(&ring_of(q)->head, ++q->head, __ATOMIC_RELEASE);

    q->pending--;
    op_free(op);
    process_wake_reader(q->owner);
}

static void fail_all(struct op_list *list, int64_t error) {
    while (list->first != NULL) {
        struct op *op = list->first;
        list_remove(op);
        op_finish(op, error, 0);
    }
}

void queue_destroy(struct queue *q) {
    for (int i = 0; i < ops_used; i++) {
        if (ops[i].queue != q)
            continue;
        list_remove(&ops[i]);
        if (ops[i].object != NULL)
            object_put(ops[i].object);
        op_free(&ops[i]);
    }
    object_put(&q->memory->object);
}

void lane_destroy(struct lane *l) {
    if (l->peer != NULL) {
        l->peer->peer = NULL;
        fail_all(&l->peer->out, -EPIPE);
        fail_all(&l->peer->in, -EPIPE);
    }
    fail_all(&l->out, -ECANCELED);
    fail_all(&l->in, -ECANCELED);
}

int64_t ipc_queue_create(uint32_t entries, uint64_t user_ring) {
    if (entries == 0 || entries > NARC_MAX_ENTRIES || (entries & (entries - 1)))
        return -EINVAL;
    if (!vmm_user_ok(user_ring, sizeof(uint64_t), true))
        return -EFAULT;

    struct process *p = process_current();
    struct queue *q = kcalloc(1, sizeof(struct queue));
    struct memory *m = memory_create(1 + (entries + EVENTS_PER_PAGE - 1) / EVENTS_PER_PAGE);
    if (q == NULL || m == NULL) {
        kfree(q);
        if (m != NULL)
            object_put(&m->object);
        return -ENOMEM;
    }
    object_init(&q->object, OBJECT_QUEUE);
    q->owner = p;
    q->memory = m;
    q->entries = entries;
    ring_of(q)->entries = entries;

    // events are written for one process so the handle never leaves it
    int64_t handle = handle_install(p, &q->object, 0);
    int64_t addr = handle < 0 ? handle : memory_map(p, m, true, false);
    if (addr < 0) {
        if (handle > 0)
            handle_close(handle);
        else
            object_put(&q->object);
        return addr;
    }
    *(uint64_t *)user_ring = addr;
    return handle;
}

int64_t ipc_timer(int64_t queue, uint64_t ms, uint64_t context) {
    struct handle *h;
    int64_t err = handle_get(queue, OBJECT_QUEUE, 0, &h);
    if (err < 0)
        return err;
    struct queue *q = (struct queue *)h->object;
    err = reserve(q, 1);
    if (err < 0)
        return err;

    struct op *op = op_alloc(q, context);
    op->deadline = timer_get_ticks() + ms / MS_PER_TICK + 1;
    list_append(&timers, op);
    return 0;
}

void ipc_tick(void) {
    uint64_t now = timer_get_ticks();
    for (struct op *op = timers.first; op != NULL;) {
        struct op *next = op->next;
        if (now >= op->deadline) {
            list_remove(op);
            op_finish(op, 0, 0);
        }
        op = next;
    }
}

static bool lane_pair(struct lane **a, struct lane **b) {
    *a = kcalloc(1, sizeof(struct lane));
    *b = kcalloc(1, sizeof(struct lane));
    if (*a == NULL || *b == NULL) {
        kfree(*a);
        kfree(*b);
        return false;
    }
    object_init(&(*a)->object, OBJECT_LANE);
    object_init(&(*b)->object, OBJECT_LANE);
    (*a)->peer = *b;
    (*b)->peer = *a;
    return true;
}

static int64_t install_lanes(struct process *pa, struct process *pb, int64_t *ha, int64_t *hb) {
    struct lane *a, *b;
    if (!lane_pair(&a, &b))
        return -ENOMEM;

    uint32_t rights = NARC_READ | NARC_WRITE | NARC_TRANSFER;
    *ha = handle_install(pa, &a->object, rights);
    *hb = handle_install(pb, &b->object, rights);
    if (*ha > 0 && *hb > 0)
        return 0;

    if (*ha > 0)
        pa->handles[*ha - 1].object = NULL;
    if (*hb > 0)
        pb->handles[*hb - 1].object = NULL;
    object_put(&a->object);
    object_put(&b->object);
    return -EMFILE;
}

int64_t ipc_lane_create(uint64_t user_handles) {
    if (!vmm_user_ok(user_handles, 2 * sizeof(int64_t), true))
        return -EFAULT;
    struct process *p = process_current();
    int64_t *handles = (int64_t *)user_handles;
    int64_t a, b;
    int64_t err = install_lanes(p, p, &a, &b);
    if (err < 0)
        return err;
    handles[0] = a;
    handles[1] = b;
    return 0;
}

static uint8_t *op_page(struct op *op, uint64_t offset, bool write) {
    uint64_t phys = vmm_user_phys(op->queue->owner->pml4, op->buffer + offset, write);
    return phys != 0 ? vmm_phys_to_virt(phys) : NULL;
}

// straight from one address space into the other
static int64_t copy_message(struct op *from, struct op *to) {
    if (from->length > to->length)
        return -EMSGSIZE;

    for (uint64_t done = 0; done < from->length;) {
        uint8_t *src = op_page(from, done, false);
        uint8_t *dst = op_page(to, done, true);
        if (src == NULL || dst == NULL)
            return -EFAULT;

        uint64_t n = from->length - done;
        uint64_t src_left = PAGE_SIZE - ((from->buffer + done) & (PAGE_SIZE - 1));
        uint64_t dst_left = PAGE_SIZE - ((to->buffer + done) & (PAGE_SIZE - 1));
        n = n < src_left ? n : src_left;
        n = n < dst_left ? n : dst_left;
        memcpy(dst, src, n);
        done += n;
    }
    return from->length;
}

static void transfer(struct op *out, struct op *in) {
    int64_t result = -EPROTO;
    int64_t out_handle = 0;
    int64_t in_handle = 0;

    if (out->type == NARC_SEND && in->type == NARC_RECV) {
        result = copy_message(out, in);
    } else if (out->type == NARC_PUSH && in->type == NARC_PULL) {
        result = handle_install(in->queue->owner, out->object, out->rights);
        if (result > 0) {
            in_handle = result;
            out->object = NULL;
            result = 0;
        }
    } else if (out->type == NARC_OFFER && in->type == NARC_ACCEPT) {
        result = install_lanes(out->queue->owner, in->queue->owner, &out_handle, &in_handle);
        if (result < 0)
            out_handle = in_handle = 0;
    }

    op_finish(out, result, out_handle);
    op_finish(in, result, in_handle);
}

// moves everything that l wants to give and its peer is ready to take
static void lane_pump(struct lane *l) {
    while (l->peer != NULL && l->out.first != NULL && l->peer->in.first != NULL) {
        struct op *out = l->out.first;
        struct op *in = l->peer->in.first;
        list_remove(out);
        list_remove(in);
        transfer(out, in);
    }
}

int64_t ipc_submit(int64_t queue, int64_t lane, uint64_t user_actions, uint64_t count) {
    struct handle *qh, *lh;
    int64_t err = handle_get(queue, OBJECT_QUEUE, 0, &qh);
    if (err == 0)
        err = handle_get(lane, OBJECT_LANE, 0, &lh);
    if (err < 0)
        return err;
    if (count == 0 || count > NARC_MAX_ACTIONS)
        return -EINVAL;
    if (!vmm_user_ok(user_actions, count * sizeof(struct narc_action), false))
        return -EFAULT;

    struct narc_action actions[NARC_MAX_ACTIONS];
    struct handle *pushed[NARC_MAX_ACTIONS];
    memcpy(actions, (const void *)user_actions, count * sizeof(struct narc_action));

    struct queue *q = (struct queue *)qh->object;
    struct lane *l = (struct lane *)lh->object;
    err = reserve(q, count);

    // all of them are checked first so either every action gets an event or none does
    for (uint64_t i = 0; i < count && err == 0; i++) {
        struct narc_action *a = &actions[i];
        if (a->type < NARC_SEND || a->type > NARC_ACCEPT || a->length > NARC_MAX_MESSAGE)
            err = -EINVAL;
        else if (a->type == NARC_PUSH)
            err = handle_get(a->handle, OBJECT_ANY, NARC_TRANSFER, &pushed[i]);
    }
    if (err < 0)
        return err;

    for (uint64_t i = 0; i < count; i++) {
        struct narc_action *a = &actions[i];
        struct op *op = op_alloc(q, a->context);
        op->type = a->type;
        op->buffer = a->buffer;
        op->length = a->length;
        if (a->type == NARC_PUSH) {
            op->object = pushed[i]->object;
            op->object->refs++;
            op->rights = a->rights & pushed[i]->rights & ~NARC_INHERIT;
        }

        bool out = a->type == NARC_SEND || a->type == NARC_PUSH || a->type == NARC_OFFER;
        if (l->peer == NULL)
            op_finish(op, -EPIPE, 0);
        else
            list_append(out ? &l->out : &l->in, op);
    }

    lane_pump(l);
    if (l->peer != NULL)
        lane_pump(l->peer);
    return 0;
}

uint64_t ipc_syscall(struct interrupt_frame *regs) {
    int64_t r = -ENOSYS;

    switch (regs->rax) {
    case NARC_HANDLE_CLOSE:
        r = handle_close(regs->rdi);
        break;
    case NARC_HANDLE_DUP:
        r = handle_dup(regs->rdi, regs->rsi);
        break;
    case NARC_MEMORY_CREATE:
        r = ipc_memory_create(regs->rdi);
        break;
    case NARC_MEMORY_MAP:
        r = ipc_memory_map(regs->rdi, regs->rsi != 0);
        break;
    case NARC_MEMORY_UNMAP:
        r = ipc_memory_unmap(regs->rdi);
        break;
    case NARC_QUEUE_CREATE:
        r = ipc_queue_create(regs->rdi, regs->rsi);
        break;
    case NARC_QUEUE_WAIT: {
        struct handle *h;
        r = handle_get(regs->rdi, OBJECT_QUEUE, 0, &h);
        if (r == 0 && ipc_queue_empty((struct queue *)h->object))
            return process_retry(regs);
        break;
    }
    case NARC_TIMER:
        r = ipc_timer(regs->rdi, regs->rsi, regs->rdx);
        break;
    case NARC_LANE_CREATE:
        r = ipc_lane_create(regs->rdi);
        break;
    case NARC_SUBMIT:
        r = ipc_submit(regs->rdi, regs->rsi, regs->rdx, regs->r10);
        break;
    }

    regs->rax = r;
    return (uint64_t)regs;
}
