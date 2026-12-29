#include <DAPS/export/inc/tcpip6/socket_types.h>

#include <hal/aosl_hal_errno.h>

int aosl_hal_errno_convert(int errnum)
{
  if (0 == errnum) {
    return AOSL_HAL_RET_SUCCESS;
  }

  /* W307 also schedules a writable event on transient send-buffer exhaustion. */
  if (EWOULDBLOCK == errnum || ENOBUFS == errnum) {
    return AOSL_HAL_RET_EAGAIN;
  }

  if (errnum == EINPROGRESS || errnum == EALREADY) {
    return AOSL_HAL_RET_EINPROGRESS;
  }
  if (errnum == EINTR) {
    return AOSL_HAL_RET_EINTR;
  }
  return AOSL_HAL_RET_FAILURE;
}
