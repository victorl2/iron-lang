/* Phase 2 Plan 05 Task 01 (CORE-14, CORE-15) -- Coalescing mailbox impl.
 *
 * Shutdown is immediate. A compile stays in its slot until the edit
 * burst ends or the maximum delay expires. In the meantime diagnostic
 * pulls can run without restarting either timer.
 *
 * All synchronization uses the IRON_MUTEX_* / IRON_COND_* macros from
 * src/runtime/iron_runtime.h. This mirrors the writer queue pattern in
 * src/lsp/transport/writer.c and avoids direct pthread_* calls. */

#include "lsp/workers/mailbox.h"
#include "runtime/iron_runtime.h"

#include <stdlib.h>
#include <string.h>

/* Allow a short pause for typing, but no more than four such intervals
 * from the first edit, even when edits keep arriving. */
#define ILSP_DEBOUNCE_MS 150
#define ILSP_MAX_DEBOUNCE_MS (4 * ILSP_DEBOUNCE_MS)

struct IronLsp_Mailbox {
    iron_mutex_t        lock;
    iron_cond_t         cond;

    /* Lock-free flag for ilsp_mailbox_shutdown_pending -- callers that
     * only need to peek at shutdown can do so without the lock. */
    _Atomic bool        shutdown_flag;

    bool                compile_has;
    bool                pull_has;
    bool                shutdown_has;

    Iron_Deadline       quiet;
    Iron_Deadline       limit;
    IronLsp_MailboxMsg  compile;
    IronLsp_MailboxMsg  pull;
};

IronLsp_Mailbox *ilsp_mailbox_create(void) {
    IronLsp_Mailbox *m = (IronLsp_Mailbox *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    IRON_MUTEX_INIT(m->lock);
    IRON_COND_INIT(m->cond);
    atomic_init(&m->shutdown_flag, false);
    m->compile_has  = false;
    m->pull_has     = false;
    m->shutdown_has = false;
    return m;
}

void ilsp_mailbox_destroy(IronLsp_Mailbox *m) {
    if (!m) return;
    /* Free any lingering pull request id. Caller is expected to have
     * drained all messages (worker joined) before destroying. */
    if (m->pull_has && m->pull.pull_request_id) {
        free(m->pull.pull_request_id);
    }
    IRON_COND_DESTROY(m->cond);
    IRON_MUTEX_DESTROY(m->lock);
    free(m);
}

void ilsp_mailbox_post_compile(IronLsp_Mailbox *m,
                                int32_t          version,
                                _Atomic bool    *cancel_flag) {
    if (!m) return;
    IRON_MUTEX_LOCK(m->lock);
    /* Replace-in-place: if a COMPILE is already pending, overwrite the
     * version and cancel_flag. The previous cancel_flag pointer is owned
     * by the cancel registry (not us), so we do NOT free it. */
    if (!m->compile_has)
        m->limit = Iron_deadline_from_timeout_ms(ILSP_MAX_DEBOUNCE_MS);
    m->quiet = Iron_deadline_from_timeout_ms(ILSP_DEBOUNCE_MS);
    m->compile.kind            = ILSP_MSG_COMPILE;
    m->compile.version         = version;
    m->compile.cancel_flag     = cancel_flag;
    m->compile.pull_request_id = NULL;
    m->compile_has             = true;
    IRON_COND_SIGNAL(m->cond);
    IRON_MUTEX_UNLOCK(m->lock);
}

char *ilsp_mailbox_post_pull(IronLsp_Mailbox *m,
                             int32_t          version,
                             const char      *request_id) {
    if (!m) return NULL;
    char *dup = request_id ? strdup(request_id) : NULL;
    char *displaced = NULL;
    IRON_MUTEX_LOCK(m->lock);
    /* If a pull is already pending, the new one replaces it; the caller
     * answers the old request. */
    if (m->pull_has && m->pull.pull_request_id) {
        displaced = m->pull.pull_request_id;
    }
    m->pull.kind            = ILSP_MSG_PULL_DIAGNOSTIC;
    m->pull.version         = version;
    m->pull.cancel_flag     = NULL;
    m->pull.pull_request_id = dup;
    m->pull_has             = true;
    IRON_COND_SIGNAL(m->cond);
    IRON_MUTEX_UNLOCK(m->lock);
    return displaced;
}

char *ilsp_mailbox_take_pull(IronLsp_Mailbox *m) {
    if (!m) return NULL;
    char *id = NULL;
    IRON_MUTEX_LOCK(m->lock);
    if (m->pull_has) {
        id = m->pull.pull_request_id;
        m->pull.pull_request_id = NULL;
        m->pull_has = false;
    }
    IRON_MUTEX_UNLOCK(m->lock);
    return id;
}

void ilsp_mailbox_post_shutdown(IronLsp_Mailbox *m) {
    if (!m) return;
    /* Set the lock-free flag first so shutdown_pending() readers observe
     * it even before we acquire the mutex. */
    atomic_store(&m->shutdown_flag, true);
    IRON_MUTEX_LOCK(m->lock);
    m->shutdown_has = true;
    IRON_COND_BROADCAST(m->cond);
    IRON_MUTEX_UNLOCK(m->lock);
}

IronLsp_MailboxMsg ilsp_mailbox_dequeue(IronLsp_Mailbox *m) {
    IronLsp_MailboxMsg out = {0};
    if (!m) { out.kind = ILSP_MSG_NONE; return out; }

    IRON_MUTEX_LOCK(m->lock);
    for (;;) {
        if (m->shutdown_has) {
            out.kind = ILSP_MSG_SHUTDOWN;
            m->shutdown_has = false;
            break;
        }
        int wait_ms = 0;
        if (m->compile_has) {
            Iron_Deadline due = m->quiet.deadline_mono_ms < m->limit.deadline_mono_ms
                ? m->quiet : m->limit;
            wait_ms = Iron_deadline_remaining_ms(due);
            if (!wait_ms) {
                out = m->compile;
                m->compile_has = false;
                break;
            }
        }
        if (m->pull_has) {
            out = m->pull;
            m->pull.pull_request_id = NULL;
            m->pull_has = false;
            break;
        }
        /* Recheck all slots under the lock after every wake. A pull can
         * be withdrawn, or a wake can have no corresponding post. */
        if (!m->compile_has) {
            IRON_COND_WAIT(m->cond, m->lock);
        } else if (iron_cond_timedwait_ms(&m->cond, &m->lock, wait_ms) == IRON_TIMEDWAIT_ERROR) {
            /* A failed wait must not strand the compile or spin. */
            m->limit = Iron_deadline_from_timeout_ms(0);
        }
    }
    IRON_MUTEX_UNLOCK(m->lock);
    return out;
}

bool ilsp_mailbox_shutdown_pending(const IronLsp_Mailbox *m) {
    if (!m) return false;
    /* Cast away const for the atomic load. */
    IronLsp_Mailbox *mm = (IronLsp_Mailbox *)m;
    return atomic_load(&mm->shutdown_flag);
}
