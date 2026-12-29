#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <hal/aosl_hal_atomic.h>
#include <hal/aosl_hal_log.h>
#include <hal/aosl_hal_time.h>

/*
 * 以下是 8910FF 基线的可选符号。弱引用不会主动从静态库拉入目标文件，
 * 请在固件 Map 中确认实际链接的实现。缺少符号时自动降级，无需客户注册回调。
 * 若同名接口的参数、返回值或数据格式不同，请在本文件同步调整声明和调用，
 * 或去掉对应调用。不要为缺失接口添加返回固定值的空实现。
 */
#if defined(__CC_ARM)
#define UUID_WEAK __weak
#elif defined(__GNUC__) || defined(__clang__)
#define UUID_WEAK __attribute__((weak))
#endif

#ifdef UUID_WEAK
extern UUID_WEAK int EFUSE_HAL_ReadUid(unsigned char *id);
extern UUID_WEAK uint32_t TM_GetTotalSeconds(void);
extern UUID_WEAK uint32_t SLEEP_GetCur32kNum(void);
extern UUID_WEAK uint32_t timer_Get20MRealTimer4(void);
extern UUID_WEAK int ag_mbedtls_sha256(const unsigned char *input, size_t len,
                                       unsigned char *output, int is224);
#endif

/* 与 aosl_hal_os_version() 共用平台名。移植时只在此修改，勿使用设备序列号。 */
static const char s_os_version[] = "spreadtrum 8910";
static intptr_t s_uuid_sequence;

typedef struct {
  uint32_t uid[2];
  uint32_t seconds;
  uint32_t ticks;
  uint32_t timer4;
  uint32_t sequence;
  char platform[sizeof(s_os_version)];
  unsigned char imei_factor[12];
} uuid_input_t;

static void uuid_trace(const char *format, ...)
{
  va_list args;
  va_start(args, format);
  aosl_hal_printf(format, args);
  va_end(args);
}

#define UUID_LOG(fmt, ...) uuid_trace("[UUID] " fmt "\n", __VA_ARGS__)

static void uuid_hex(char *text, const unsigned char *bytes, size_t len)
{
  static const char hex[] = "0123456789abcdef";
  size_t i;

  for (i = 0; i < len; ++i) {
    text[2 * i] = hex[bytes[i] >> 4];
    text[2 * i + 1] = hex[bytes[i] & 15];
  }
  text[2 * len] = '\0';
}

#ifdef UUID_WEAK
/* 平台私有弱声明，避免强制客户导入蜂窝协议栈头文件。此处 BOOLEAN 为
 * unsigned char，首卡槽枚举值为 0。若 BSP 的原型或输出格式不同，请同时
 * 调整以下声明与读取代码，或禁用本次采样。缺少符号时无需提供空实现。 */
extern UUID_WEAK unsigned char MNNV_GetIMEIEx(int slot, unsigned char imei[8]);

/* 首字节低半字节是类型标记，后面按低位在前的顺序存放 15 位数字。
 * 忽略标记差异，拒绝未写入、无效 BCD 及全部数字相同的占位值。 */
static int uuid_valid_imei(const unsigned char imei[8], char digits[16])
{
  int i;
  int different = 0;

  for (i = 1; i < 16; ++i) {
    unsigned int digit = (imei[i / 2] >> ((i & 1) * 4)) & 15U;
    if (digit > 9U) {
      return 0;
    }
    digits[i - 1] = (char)('0' + digit);
    if (digit != (unsigned int)(imei[0] >> 4)) {
      different = 1;
    }
  }
  digits[15] = '\0';
  return different;
}

/* 使用 volatile 写清除临时数据，独立链接 AOSL 时也无需外部清零函数。 */
static void uuid_clear(void *buf, size_t size)
{
  volatile unsigned char *p = (volatile unsigned char *)buf;
  while (size > 0) {
    *p++ = 0;
    --size;
  }
}

/* 两个调用点均先检查弱符号。失败时输出缓冲区无效，不读取它。 */
static int uuid_sha256(const char *stage, uint32_t seq, const unsigned char *data,
                       size_t len, unsigned char digest[32])
{
  char hex[65];
  int rc = ag_mbedtls_sha256(data, len, digest, 0);

  if (rc == 0) {
    uuid_hex(hex, digest, 32);
  }
  UUID_LOG("%s seq=%lu ag_mbedtls_sha256 len=%u rc=%d digest=%s",
           stage, (unsigned long)seq, (unsigned)len, rc, rc == 0 ? hex : "unavailable");
  uuid_clear(hex, sizeof(hex));
  return rc;
}

enum { IMEI_UNTRIED, IMEI_ATTEMPTED, IMEI_READY };
static intptr_t s_imei_state;
static unsigned char s_imei_factor[12];
#endif

void aosl_hal_uuid_prepare(void)
{
#ifdef UUID_WEAK
  unsigned char imei[8] = {0};
  unsigned char data[sizeof(s_os_version) + 8];
  unsigned char digest[32];
  char raw[17];
  char digits[16];
  intptr_t state;
  int rc;
  int valid;

  /* 只在业务线程首次启动通话时尝试一次。原子比较交换返回旧值。
   * 任一接口不可用或读取失败，沿用原 UUID 输入，不阻塞其他调用者。 */
  UUID_LOG("prepare platform=%s MNNV_GetIMEIEx=%s ag_mbedtls_sha256=%s", s_os_version,
           MNNV_GetIMEIEx != NULL ? "present" : "missing",
           ag_mbedtls_sha256 != NULL ? "present" : "missing");
  if (ag_mbedtls_sha256 == NULL || MNNV_GetIMEIEx == NULL) {
    UUID_LOG("prepare skip IMEI: missing %s", ag_mbedtls_sha256 == NULL ? "ag_mbedtls_sha256" : "MNNV_GetIMEIEx");
    return;
  }
  state = aosl_hal_atomic_cmpxchg(&s_imei_state, IMEI_UNTRIED, IMEI_ATTEMPTED);
  if (state != IMEI_UNTRIED) {
    UUID_LOG("prepare skip IMEI: cache=%s", state == IMEI_READY ? "ready" : "attempted");
    return;
  }

  /* GetIMEIEx 同步读取首卡槽的 8 字节 BCD 数据，与当前联网卡无关。
   * 若 BSP 返回文本或要求其他调用上下文，请先适配或跳过此步骤，
   * 不可直接将字符串写入此缓冲区。 */
  rc = MNNV_GetIMEIEx(0, imei);
  valid = rc && uuid_valid_imei(imei, digits);
  uuid_hex(raw, imei, 8);
  UUID_LOG("prepare MNNV_GetIMEIEx slot=0 rc=%d raw=%s imei=%s valid=%d",
           rc, raw, valid ? digits : "unavailable", valid);
  uuid_clear(raw, sizeof(raw));
  uuid_clear(digits, sizeof(digits));
  if (valid) {
    imei[0] &= 0xf0U;
    memcpy(data, s_os_version, sizeof(s_os_version));
    memcpy(data + sizeof(s_os_version), imei, 8);
    /* 只缓存与机型混合后的摘要片段。散列失败不使用原文替代。 */
    if (uuid_sha256("prepare", 0, data, sizeof(data), digest) == 0) {
      memcpy(s_imei_factor, digest, sizeof(s_imei_factor));
      aosl_hal_wmb();
      aosl_hal_atomic_set(&s_imei_state, IMEI_READY);
      UUID_LOG("prepare IMEI cache=ready bytes=%u", (unsigned)sizeof(s_imei_factor));
    }
    uuid_clear(data, sizeof(data));
    uuid_clear(digest, sizeof(digest));
  } else {
    UUID_LOG("prepare ag_mbedtls_sha256 skipped: %s", rc ? "invalid IMEI" : "IMEI read failed");
  }
  uuid_clear(imei, sizeof(imei));
#else
  UUID_LOG("prepare platform=%s weak symbols unsupported", s_os_version);
#endif
}

static void uuid_read_platform(uuid_input_t *input)
{
  unsigned long seq = (unsigned long)input->sequence;
#ifdef UUID_WEAK
  /*
   * UIX8910 的 EFUSE_HAL_ReadUid 成功返回 0，写入 8 字节二进制芯片 ID，
   * 不带字符串结束符。日志按原始字节顺序显示。其他基线若返回
   * 文本或长度不同，请按 BSP 约定调整缓冲区和转换方式。无此接口、读取失败
   * 或 ID 未烧录时保留零值，仍能生成 UUID，但跨设备的区分能力会降低。
   */
  if (EFUSE_HAL_ReadUid != NULL) {
    uint32_t id[8] = {0};
    char raw[17];
    int rc = EFUSE_HAL_ReadUid((unsigned char *)id);
    int valid = rc == 0 && (id[0] | id[1]) != 0 && (id[0] & id[1]) != UINT32_MAX;
    if (valid) {
      input->uid[0] = id[0];
      input->uid[1] = id[1];
    }
    uuid_hex(raw, (const unsigned char *)id, 8);
    UUID_LOG("seq=%lu EFUSE_HAL_ReadUid rc=%d raw=%s used=%d", seq, rc, raw, valid);
    uuid_clear(raw, sizeof(raw));
  } else {
    UUID_LOG("seq=%lu EFUSE_HAL_ReadUid missing used=0", seq);
  }

  /* 系统秒数用于区分不同启动时间。可替换为本机 RTC 读秒接口。
   * 无 RTC 或尚未校时时允许为 0，不等待网络授时。 */
  if (TM_GetTotalSeconds != NULL) {
    input->seconds = TM_GetTotalSeconds();
  }

  /* Timer4 在此基线上每 0.5 微秒计数一次。其他基线可换成已运行的高精度
   * 自由计数器。没有时保留 0，不在此处启动定时器或直接访问寄存器。 */
  if (timer_Get20MRealTimer4 != NULL) {
    input->timer4 = timer_Get20MRealTimer4();
  }

  /* 32K 计数和本平台的毫秒时钟同源，只读取一个。没有 32K 接口时，
   * 自动使用下面的 AOSL 毫秒时钟，无需休眠等待计数变化。 */
  if (SLEEP_GetCur32kNum != NULL) {
    input->ticks = SLEEP_GetCur32kNum();
  } else {
    input->ticks = (uint32_t)aosl_hal_get_tick_ms();
  }
  UUID_LOG("seq=%lu TM_GetTotalSeconds=%s%lu timer_Get20MRealTimer4=%s%lu", seq,
           TM_GetTotalSeconds != NULL ? "" : "missing/default:", (unsigned long)input->seconds,
           timer_Get20MRealTimer4 != NULL ? "" : "missing/default:", (unsigned long)input->timer4);
  UUID_LOG("seq=%lu SLEEP_GetCur32kNum=%s%lu", seq,
           SLEEP_GetCur32kNum != NULL ? "" : "missing aosl_hal_get_tick_ms=", (unsigned long)input->ticks);
#else
  /* AOSL 必备时间接口。若无 SCI_GetTickCount，请在 aosl_hal_time.c
   * 将 aosl_hal_get_tick_ms 适配到本系统的单调毫秒时钟。 */
  input->ticks = (uint32_t)aosl_hal_get_tick_ms();
  UUID_LOG("seq=%lu weak symbols unsupported aosl_hal_get_tick_ms=%lu", seq, (unsigned long)input->ticks);
#endif
}

/* 无 SHA-256 时仅用于分散会话标识的位分布，不作为安全随机数源。 */
static uint32_t uuid_mix32(uint32_t x)
{
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  return x ^ (x >> 16);
}

static void uuid_digest(uuid_input_t *input, unsigned char out[32])
{
  uint32_t words[4];
  uint32_t model = 0;
  size_t i;
#ifdef UUID_WEAK
  /* 未准备好时按原长度散列。写入方只发布一次，读方不等待 NV 或 RPC。 */
  size_t input_len = offsetof(uuid_input_t, imei_factor);
  int use_imei = aosl_hal_atomic_read(&s_imei_state) == IMEI_READY;
  if (use_imei) {
    aosl_hal_rmb();
    memcpy(input->imei_factor, s_imei_factor, sizeof(s_imei_factor));
    input_len = sizeof(*input);
  }

  /* RTSA 内置 mbedTLS 的 SHA-256，最后一参 0 选择 SHA-256，成功返回 0。
   * 若基线只提供其他散列接口，可在这里适配。独立链接 AOSL、没有该符号
   * 或计算失败时自动走下方混合逻辑，不要求客户另外链接 mbedTLS。 */
  if (ag_mbedtls_sha256 != NULL) {
    if (uuid_sha256("generate", input->sequence, (const unsigned char *)input, input_len, out) == 0) {
      UUID_LOG("seq=%lu platform=%s imei_used=%d", (unsigned long)input->sequence, s_os_version, use_imei);
      return;
    }
  } else {
    UUID_LOG("seq=%lu ag_mbedtls_sha256 missing", (unsigned long)input->sequence);
  }
#endif
  UUID_LOG("seq=%lu platform=%s fallback=uuid_mix32 imei_used=0",
           (unsigned long)input->sequence, s_os_version);
  /* 没有 SHA-256 时也混入完整平台名，避免不同机型相同输入总得到相同结果。 */
  for (i = 0; i < sizeof(input->platform); ++i) {
    model = model * 31U + (unsigned char)input->platform[i];
  }
  words[0] = uuid_mix32(model ^ input->sequence ^ input->uid[0] ^ input->seconds);
  words[1] = uuid_mix32(words[0] ^ input->uid[1] ^ input->ticks);
  words[2] = uuid_mix32(words[1] ^ input->timer4 ^ 0x9e3779b9U);
  words[3] = uuid_mix32(words[2] + input->sequence);
  words[0] = uuid_mix32(words[0] + words[3]);
  words[1] = uuid_mix32(words[1] + words[0]);
  memcpy(out, words, sizeof(words));
}

int aosl_hal_get_uuid(char buf[], int buf_sz)
{
  uuid_input_t input;
  unsigned char digest[32];

  if (buf == NULL || buf_sz < 33) {
    UUID_LOG("generate rc=-1 null_buf=%d buf_sz=%d", buf == NULL, buf_sz);
    return -1;
  }

  /* 平台名也进入散列，不作为固定前缀。清零可选字段及结构体填充字节。 */
  memset(&input, 0, sizeof(input));
  memcpy(input.platform, s_os_version, sizeof(s_os_version));

  /* 同一次开机内所有线程、所有通话共用序号，挂断时不复位。此函数由
   * aosl_hal_atomic.c 提供。若移植到其他 OS，请用返回新值的原子加法
   * 或等价临界区实现，不能替换为普通 ++。 */
  input.sequence = (uint32_t)aosl_hal_atomic_add(1, &s_uuid_sequence);
  uuid_read_platform(&input);
  uuid_digest(&input, digest);

  /* RTSA 要求 32 个十六进制字符和结尾的 NUL，序号和时间都不明文拼接。 */
  uuid_hex(buf, digest, 16);
  UUID_LOG("seq=%lu generate rc=0 uuid=%s", (unsigned long)input.sequence, buf);
  return 0;
}

int aosl_hal_os_version (char buf [], int buf_sz)
{
  snprintf(buf, buf_sz, "%s", s_os_version);
  return 0;
}
