#include <DAPS/export/inc/tcpip6/socket_types.h>
#include <DAPS/export/inc/tcpip6/socket_api.h>

#include <hal/aosl_hal_errno.h>
#include <hal/aosl_hal_iomp.h>
#include <hal/aosl_hal_memory.h>
#include <hal/aosl_hal_time.h>

#include <string.h>
#include <DAPS/export/inc/in_message.h>
#include <RTOS/export/inc/os_apiext.h>
#include <RTOS/export/inc/threadx_os.h>
#include <RTOS/export/inc/sci_api.h>

/* AOSL workers each own one dedicated signal queue. Never read the queue
 * of a caller-owned UI or application thread. */
static TX_QUEUE *worker_queue(BLOCK_ID owner)
{
  SCI_THREAD_T *thread = (SCI_THREAD_T *)SCI_GetThreadBlockFromId(owner);
  if (!thread || thread->queue.tx_queue_message_size != SCI_QUEUE_ITEM_SIZE ||
      !thread->queue.tx_queue_name || strcmp(thread->queue.tx_queue_name, "aosl") != 0) {
    return NULL;
  }
  return &thread->queue;
}

#if AOSL_HAL_HAVE_SELECT

fd_set_t aosl_hal_fdset_create()
{
  sci_fd_set *fds = aosl_hal_malloc(sizeof(sci_fd_set));
  return (fd_set_t)fds;
}

void aosl_hal_fdset_destroy(fd_set_t fdset)
{
  if (fdset) {
    aosl_hal_free(fdset);
  }
}

void aosl_hal_fdset_zero(fd_set_t fdset)
{
  SCI_FD_ZERO((sci_fd_set *)fdset);
}

void aosl_hal_fdset_set(fd_set_t fdset, aosl_fd_t fd)
{
  SCI_FD_SET((TCPIP_SOCKET_T)fd, (sci_fd_set *)fdset);
}

void aosl_hal_fdset_clr(fd_set_t fdset, aosl_fd_t fd)
{
  SCI_FD_CLR((TCPIP_SOCKET_T)fd, (sci_fd_set *)fdset);
}

int aosl_hal_fdset_isset(fd_set_t fdset, aosl_fd_t fd)
{
  return SCI_FD_ISSET((TCPIP_SOCKET_T)fd, (sci_fd_set *)fdset);
}

int aosl_hal_select(int nfds, fd_set_t readfds, fd_set_t writefds, fd_set_t exceptfds, int timeout)
{
  int err;
  long to = 0;
  (void)nfds;
  if (timeout > 0) {
    /* sci_sock_select takes tenths of a second. */
    to = 1 + (timeout - 1) / 100;
  }

  err = sci_sock_select((sci_fd_set *)readfds, (sci_fd_set *)writefds, (sci_fd_set *)exceptfds, to);
  if (err < 0) {
    err = aosl_hal_errno_convert(err);
    return err;
  }

  return err;
}

#elif AOSL_HAL_HAVE_EPOLL

#if AOSL_W217_DIRECT_WAKE
#include <hal/aosl_hal_atomic.h>
#endif

/* SCI sockets are opaque 32-bit handles. Keep the BSP's select capacity,
 * including the MPQ wake socket, and coalesce notifications per socket. */
#define MAX_WATCHES (sizeof(((sci_fd_set *)0)->fd_array) / sizeof(TCPIP_SOCKET_T))
#define MAX_POLLERS 12U

typedef struct {
  BLOCK_ID owner;
  TX_QUEUE *queue;
  unsigned int count;
#if AOSL_W217_DIRECT_WAKE
  int wake_reader, wake_writer;
  uint16_t wake_port;
  intptr_t pending;
  int udp_ready;
  unsigned int direct_kicks, udp_kicks;
#endif
  aosl_poll_event_t watch[MAX_WATCHES];
} sci_epoll_t;

/* MPQ operations run on the owning thread. Only handle allocation and
 * removal are shared. Use nonnegative IDs even when RAM is above 2 GiB. */
static sci_epoll_t *pollers[MAX_POLLERS];

#if AOSL_W217_DIRECT_WAKE
/* Only publish confirmed MPQ pairs. A sender holds an MPQ reference until
 * its kick returns, so the matched poller cannot be destroyed meanwhile. */
static intptr_t wake_readers[MAX_POLLERS];
static intptr_t wake_writers[MAX_POLLERS];

void aosl_w217_wake_endpoint(int fd, uint16_t port, int writer)
{
  BLOCK_ID owner = SCI_IdentifyThread();
  unsigned int i;
  /* os_socket_pipe binds then connects on the owner before its first ADD. */
  SCI_DisableIRQ();
  for (i = 0; i < MAX_POLLERS; ++i) {
    sci_epoll_t *set = pollers[i];
    if (!set || set->owner != owner || set->count) {
      continue;
    }
    if (!writer) {
      set->wake_reader = fd;
      set->wake_writer = 0;
      set->wake_port = port;
    } else if (port == set->wake_port) {
      set->wake_writer = fd;
    }
    break;
  }
  SCI_RestoreIRQ();
}

static sci_epoll_t *wake_target(const intptr_t *fds, int fd)
{
  unsigned int i;
  if (!fd || aosl_fd_invalid(fd)) {
    return NULL;
  }
  for (i = 0; i < MAX_POLLERS; ++i) {
    if (aosl_hal_atomic_read(&fds[i]) == fd) {
      return pollers[i];
    }
  }
  return NULL;
}

int aosl_w217_wake_write(int fd)
{
  sci_epoll_t *set = wake_target(wake_writers, fd);
  ULONG token = 0;
  UINT result;
  if (!set) {
    return 0;
  }
  /* Coalesce notifications but retain one credit for each successful kick. */
  if (aosl_hal_atomic_add(1, &set->pending) != 1) {
    return 1;
  }
  result = tx_queue_send(set->queue, &token, TX_NO_WAIT);
  /* A full queue is already readable. The waiter checks pending on both
   * sides of the receive, even when no token could be enqueued. */
  if (result == TX_SUCCESS || result == TX_QUEUE_FULL) {
    return 1;
  }
  /* Unless the owner already drained this credit, use the real UDP pair. */
  return aosl_hal_atomic_cmpxchg(&set->pending, 1, 0) != 1;
}

int aosl_w217_wake_read(int fd, void *buf, size_t count)
{
  sci_epoll_t *set = wake_target(wake_readers, fd);
  int n;
  if (!set) {
    return -1;
  }
  n = (int)aosl_hal_atomic_read(&set->pending);
  if (!n) {
    /* Drain the real socket only after a fallback READ notification. */
    if (!set->udp_ready) {
      return 0;
    }
    n = sci_sock_recv(fd, (char *)buf, (int)count, 0);
    if (n <= 0) {
      set->udp_ready = 0;
      return 0;
    }
    set->udp_kicks += n;
    return n;
  }
  if ((size_t)n > count) {
    n = (int)count;
  }
  /* os_drain_sigp ignores the data and deducts the returned byte count
   * from kick_q_count. Only the owner drains this descriptor. */
  aosl_hal_atomic_sub(n, &set->pending);
  set->direct_kicks += n;
  return n;
}

static void unregister_wake(int epfd)
{
  sci_epoll_t *set = pollers[epfd];
  if (aosl_hal_atomic_read(&wake_writers[epfd])) {
    SCI_TraceLow("[AOSL] MPQ wake direct=%u udp=%u", set->direct_kicks, set->udp_kicks);
  }
  aosl_hal_atomic_set(&wake_writers[epfd], 0);
  aosl_hal_atomic_set(&wake_readers[epfd], 0);
  aosl_hal_atomic_set(&set->pending, 0);
  set->wake_reader = set->wake_writer = 0;
  set->wake_port = 0;
  set->udp_ready = 0;
  set->direct_kicks = set->udp_kicks = 0;
}
#endif

static sci_epoll_t *get_set(int epfd)
{
  sci_epoll_t *set;
  if ((unsigned int)epfd >= MAX_POLLERS) {
    return NULL;
  }
  set = pollers[epfd];
  return set && set->owner == SCI_IdentifyThread() ? set : NULL;
}

static aosl_poll_event_t *find_watch(sci_epoll_t *set, aosl_fd_t fd)
{
  unsigned int i;
  for (i = 0; i < set->count; ++i) {
    if (set->watch[i].fd == fd) {
      return &set->watch[i];
    }
  }
  return NULL;
}

static void record_signal(sci_epoll_t *set, xSignalHeader sig)
{
  aosl_fd_t fd;
  uint32_t ready;
  aosl_poll_event_t *watch;

  switch (sig->SignalCode) {
    case SOCKET_READ_EVENT_IND:
      fd = ((SOCKET_READ_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = AOSL_POLLIN;
      break;
    case SOCKET_READ_BUFFER_STATUS_EVENT_IND:
      fd = ((SOCKET_READ_BUFFER_STATUS_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = AOSL_POLLIN;
      break;
    case SOCKET_ACCEPT_EVENT_IND:
      fd = ((SOCKET_ACCEPT_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = AOSL_POLLIN;
      break;
    case SOCKET_WRITE_EVENT_IND:
      fd = ((SOCKET_WRITE_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = AOSL_POLLOUT;
      break;
    case SOCKET_CONNECT_EVENT_IND:
      fd = ((SOCKET_CONNECT_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = ((SOCKET_CONNECT_EVENT_IND_SIG_T *)sig)->error_code ? AOSL_POLLERR : AOSL_POLLOUT;
      break;
    case SOCKET_CONNECTION_CLOSE_EVENT_IND:
      fd = ((SOCKET_CONNECTION_CLOSE_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = ((SOCKET_CONNECTION_CLOSE_EVENT_IND_SIG_T *)sig)->error_code ? AOSL_POLLERR : AOSL_POLLHUP;
      break;
    case SOCKET_FULL_CLOSED_EVENT_IND:
      fd = ((SOCKET_FULL_CLOSED_EVENT_IND_SIG_T *)sig)->socket_id;
      ready = AOSL_POLLHUP;
      break;
    default:
      return;
  }

  watch = find_watch(set, fd);
  if (watch) {
#if AOSL_W217_DIRECT_WAKE
    if (fd == set->wake_reader && ready == AOSL_POLLIN) {
      set->udp_ready = 1;
    }
#endif
    watch->revents |= ready & (watch->events | AOSL_POLLERR | AOSL_POLLHUP);
  }
}

/* A zero queue word is a wake token. Only real SCI signals need freeing. */
static UINT receive_signal(sci_epoll_t *set, ULONG ticks)
{
  xSignalHeader sig = NULL;
  UINT result = tx_queue_receive(set->queue, &sig, ticks);
  if (result == TX_SUCCESS && sig) {
    record_signal(set, sig);
    SCI_FREE_SIGNAL(sig);
  }
  return result;
}

/* Process only the current backlog so continuous traffic cannot starve timers. */
static void drain_signals(sci_epoll_t *set)
{
  ULONG left = set->queue->tx_queue_enqueued;
  while (left && receive_signal(set, TX_NO_WAIT) == TX_SUCCESS) {
    --left;
  }
}

int aosl_hal_epoll_create(void)
{
  BLOCK_ID owner = SCI_IdentifyThread();
  TX_QUEUE *queue = worker_queue(owner);
  sci_epoll_t *set;
  unsigned int i;
  if (!queue) {
    return -1;
  }
  set = aosl_hal_calloc(1, sizeof(*set));
  if (!set) {
    return -1;
  }
  set->owner = owner;
  set->queue = queue;
  SCI_DisableIRQ();
  for (i = 0; i < MAX_POLLERS; ++i) {
    if (!pollers[i]) {
      pollers[i] = set;
      break;
    }
  }
  SCI_RestoreIRQ();
  if (i < MAX_POLLERS) {
    return (int)i;
  }
  aosl_hal_free(set);
  return -1;
}

int aosl_hal_epoll_ctl(int epfd, aosl_epoll_op_e op, aosl_fd_t fd, aosl_poll_event_t *ev)
{
  sci_epoll_t *set = get_set(epfd);
  aosl_poll_event_t *watch;
  uint32 mask = AS_CLOSE;
  int result;
  if (!set || aosl_fd_invalid(fd)) {
    return AOSL_HAL_RET_FAILURE;
  }
  watch = find_watch(set, fd);

  if (op == AOSL_POLL_CTL_DEL) {
    if (!watch) {
      return AOSL_HAL_RET_FAILURE;
    }
#if AOSL_W217_DIRECT_WAKE
    if (fd == set->wake_reader) {
      unregister_wake(epfd);
    }
#endif
    result = sci_sock_asyncselect(fd, set->owner, AS_NULL);
    --set->count;
    *watch = set->watch[set->count];
    /* Forget pending events before a subsequent socket can reuse this ID. */
    drain_signals(set);
    return result == 0 ? 0 : AOSL_HAL_RET_FAILURE;
  }

  if (!ev) {
    return AOSL_HAL_RET_FAILURE;
  }
  if (op == AOSL_POLL_CTL_ADD) {
    if (watch || set->count == MAX_WATCHES) {
      return AOSL_HAL_RET_FAILURE;
    }
    drain_signals(set);
  } else if (op != AOSL_POLL_CTL_MOD || !watch) {
    return AOSL_HAL_RET_FAILURE;
  }
  if (ev->events & AOSL_POLLIN) {
    mask |= AS_READ | AS_ACCEPT;
  }
  if (ev->events & AOSL_POLLOUT) {
    mask |= AS_WRITE | AS_CONNECT;
  }
  if (sci_sock_asyncselect(fd, set->owner, mask) != 0) {
    return AOSL_HAL_RET_FAILURE;
  }

  if (!watch) {
    watch = &set->watch[set->count++];
    watch->fd = fd;
    watch->revents = 0;
  }
  watch->events = ev->events;
  watch->revents &= ev->events | AOSL_POLLERR | AOSL_POLLHUP;
#if AOSL_W217_DIRECT_WAKE
  /* et_mp.c uses plain POLLIN for sigp and POLLET for application fds. */
  if (op == AOSL_POLL_CTL_ADD && set->count == 1 && ev->events == AOSL_POLLIN &&
      fd && fd == set->wake_reader && set->wake_writer && fd != set->wake_writer) {
    aosl_hal_atomic_set(&wake_readers[epfd], fd);
    aosl_hal_atomic_set(&wake_writers[epfd], set->wake_writer);
    SCI_TraceLow("[AOSL] ThreadX direct wake enabled");
  }
#endif
  return 0;
}

int aosl_hal_epoll_wait(int epfd, aosl_poll_event_t *events, int maxevents, int timeout_ms)
{
  sci_epoll_t *set = get_set(epfd);
  unsigned int i;
  int count = 0;
  if (!set || !events || maxevents <= 0) {
    return AOSL_HAL_RET_FAILURE;
  }

  for (i = 0; i < set->count; ++i) {
    if (set->watch[i].revents) {
      break;
    }
  }
  if (i == set->count
#if AOSL_W217_DIRECT_WAKE
      && !aosl_hal_atomic_read(&set->pending)
#endif
  ) {
    /* A timed receive uses the same ThreadX queue as SCI_GetSignal. There
     * is no timer callback to race with close or to wake a later wait. */
    ULONG ticks;
    if (timeout_ms < 0) {
      ticks = TX_WAIT_FOREVER;
    } else {
      /* UWS6121E has 16384 ThreadX ticks per second. Bound large finite waits
       * before conversion so they cannot wrap into a zero or infinite wait. */
      uint32 ms = timeout_ms > 262143999 ? 262143999U : (uint32)timeout_ms;
      ticks = SCI_MILLISEONCDTOTICK(ms);
    }
    UINT result = receive_signal(set, ticks);
    if (result == TX_QUEUE_EMPTY) {
      return 0;
    }
    if (result == TX_WAIT_ABORTED) {
      return AOSL_HAL_RET_EINTR;
    }
    if (result != TX_SUCCESS) {
      return AOSL_HAL_RET_FAILURE;
    }
  }

  drain_signals(set);
#if AOSL_W217_DIRECT_WAKE
  if (aosl_hal_atomic_read(&set->pending)) {
    aosl_poll_event_t *wake = find_watch(set, set->wake_reader);
    if (wake) {
      wake->revents |= AOSL_POLLIN;
    }
  }
#endif
  for (i = 0; i < set->count && count < maxevents; ++i) {
    aosl_poll_event_t *watch = &set->watch[i];
    if (!watch->revents) {
      continue;
    }
    events[count].fd = watch->fd;
    events[count].events = watch->revents;
    events[count].revents = 0;
    watch->revents = 0;
    ++count;
  }
  /* et_mp.c retries interrupted waits with the remaining timeout. */
  return !count && timeout_ms != 0 ? AOSL_HAL_RET_EINTR : count;
}

int aosl_hal_epoll_destroy(int epfd)
{
  sci_epoll_t *set = get_set(epfd);
  int result = 0;
  if (!set) {
    return AOSL_HAL_RET_FAILURE;
  }
#if AOSL_W217_DIRECT_WAKE
  unregister_wake(epfd);
#endif
  while (set->count) {
    aosl_fd_t fd = set->watch[--set->count].fd;
    if (sci_sock_asyncselect(fd, set->owner, AS_NULL) != 0) {
      result = AOSL_HAL_RET_FAILURE;
    }
  }
  drain_signals(set);
  SCI_DisableIRQ();
  pollers[epfd] = NULL;
  SCI_RestoreIRQ();
  aosl_hal_free(set);
  return result;
}

#endif

/* AOSL resolves on its LTWP worker. The W217 synchronous resolver hardcodes
 * AF_INET, so AAAA requires the asynchronous API. While waiting on the same
 * queue as asyncselect, retain socket readiness and outstanding direct kicks.
 * The returned confirmation owns the hostent and is freed by the caller. */
ASYNC_GETHOSTBYNAME_CNF_SIG_T *aosl_w217_resolve(const char *name, uint32 family,
                                                 TCPIP_NETID_T netid)
{
  BLOCK_ID owner = SCI_IdentifyThread();
  TX_QUEUE *queue = worker_queue(owner);
  TCPIP_HOST_HANDLE request;
  uint64_t start;
#if AOSL_HAL_HAVE_EPOLL
  sci_epoll_t *set = NULL;
  unsigned int i;
  SCI_DisableIRQ();
  for (i = 0; i < MAX_POLLERS; ++i) {
    if (pollers[i] && pollers[i]->owner == owner) {
      set = pollers[i];
      break;
    }
  }
  SCI_RestoreIRQ();
#endif
  if (!queue) {
    return NULL;
  }
  start = aosl_hal_get_tick_ms();
  request = sci_async_gethostbyname_ext((char *)name, owner, 5000, family, netid);
  if (!request) {
    return NULL;
  }
  for (;;) {
    xSignalHeader sig = NULL;
    uint64_t elapsed = aosl_hal_get_tick_ms() - start;
    /* Leave time for the BSP to post a failed confirmation at its deadline. */
    if (elapsed >= 6000 ||
        tx_queue_receive(queue, &sig, SCI_MILLISEONCDTOTICK((6000u - (uint32)elapsed))) != TX_SUCCESS) {
      return NULL;
    }
    if (!sig) {
      /* A direct wake token has a corresponding count in set->pending. */
      continue;
    }
    if (sig->SignalCode == SOCKET_ASYNC_GETHOSTBYNAME_CNF) {
      ASYNC_GETHOSTBYNAME_CNF_SIG_T *cnf = (ASYNC_GETHOSTBYNAME_CNF_SIG_T *)sig;
      if (cnf->request_id == request && cnf->netid == netid) {
        return cnf;
      }
      /* Expired requests may complete after their caller timed out. */
    }
#if AOSL_HAL_HAVE_EPOLL
    else if (set) {
      record_signal(set, sig);
    }
#endif
    SCI_FREE_SIGNAL(sig);
  }
}
