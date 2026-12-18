/* ============================================================
 * mbedTLS 2.28.3 的 Strange OS 精简配置
 *
 * 通过 -DMBEDTLS_CONFIG_FILE='"mbedtls_os.h"' 生效。
 * 只保留 TLS 1.2 客户端最小集：AES-GCM/CBC + SHA256/1 + ECDHE_RSA/
 * ECDHE_ECDSA/RSA 密钥交换 + X.509 证书链验证。
 * ============================================================ */
#ifndef MBEDTLS_OS_H
#define MBEDTLS_OS_H

#define MBEDTLS_NO_DEFAULT_CONFIG

/* 关闭 MinGW 的 non-conforming snprintf/vsnprintf 兼容分支：
   我们用的是 ALT 函数（os_snprintf），不需要 mbedtls_platform_win32_*，
   而那几个函数会引用 freestanding 下不存在的 vsnprintf_s。 */
#ifdef MBEDTLS_PLATFORM_HAS_NON_CONFORMING_SNPRINTF
#undef MBEDTLS_PLATFORM_HAS_NON_CONFORMING_SNPRINTF
#endif
#ifdef MBEDTLS_PLATFORM_HAS_NON_CONFORMING_VSNPRINTF
#undef MBEDTLS_PLATFORM_HAS_NON_CONFORMING_VSNPRINTF
#endif

#include <stddef.h>
#include <stdarg.h>

/* 平台函数声明（实现见 mbedtls_os.c；config 头被所有 mbedtls 源包含） */
void* os_calloc(size_t n, size_t size);
void  os_free(void* p);
long long os_time(long long* t);
int   os_snprintf(char* s, size_t n, const char* fmt, ...);
int   os_vsnprintf(char* s, size_t n, const char* fmt, va_list ap);

/* ---------------- 平台（Strange OS） ---------------- */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_NO_STD_FUNCTIONS
#define MBEDTLS_PLATFORM_CALLOC_MACRO   os_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO     os_free
#define MBEDTLS_PLATFORM_SNPRINTF_ALT
#define MBEDTLS_PLATFORM_VSNPRINTF_ALT
#define MBEDTLS_PLATFORM_STD_SNPRINTF   os_snprintf
#define MBEDTLS_PLATFORM_STD_VSNPRINTF  os_vsnprintf
#define MBEDTLS_PLATFORM_TIME_TYPE_MACRO long long
#define MBEDTLS_PLATFORM_TIME_MACRO     os_time
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

/* ---------------- 对称密码与摘要 ---------------- */
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_MD_C
#define MBEDTLS_MD5_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA256_C

/* ---------------- 公钥 ---------------- */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_CIPHER_C

/* ---------------- X.509 ---------------- */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C

/* ---------------- 随机数 ---------------- */
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ENTROPY_C

/* ---------------- TLS 1.2 客户端 ---------------- */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_RSA_ENABLED

/* ---------------- 杂项 ---------------- */
#define MBEDTLS_NO_UDBL_DIVISION
#define MBEDTLS_HAVE_TIME

#endif /* MBEDTLS_OS_H */
