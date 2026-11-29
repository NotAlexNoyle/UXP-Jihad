/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * Jihad Browser: the device's Flash player and Adobe's signed runtime libraries (T-704).
 *
 * The webOS Flash 10.3 player keeps Adobe's signed runtime libraries (.swz: the Flex framework, the Text Layout
 * Framework) in its asset cache only once their PKCS#7 signature verifies against the root it carries: "Macromedia
 * Flash Certificate Authority", valid 2005-06-15 to 2015-06-13. It verifies with the device's OpenSSL 0.9.8
 * (X509_STORE_new, X509_STORE_add_cert, PKCS7_verify), which checks every certificate's dates against the clock. Since
 * June 2015 no signed library verifies on any webOS device: Adobe's own copies are signed by "Adobe RSL Re-signing
 * August 2025" under "Flash Player Asset Cache CA" (2007-2027) under that root, and the root has expired. A title that
 * loads one (plants-vs-zombies: Text Layout 2.0.0.232) stays white, the stock browser alike.
 *
 * Here: a store the PLAYER makes (its caller is libflashplayer.so; never libssl's or libcurl's, whose TLS keeps every
 * check) is given a verify callback that lets two errors pass and no other: a certificate expired, or not yet valid.
 * The signature over the library, the chain up to the player's own root, the purpose, and the library's SHA-256 digest
 * that the loading movie names (checked by the player apart) are all still checked. Each error let pass is one line on
 * stderr. It must live in the program image, as JihadPmLogSem.c does: the dlopened player resolves its PLT against the
 * global scope, which the program heads.
 *
 * OpenSSL 0.9.8's X509_STORE has no setter for its callback (X509_STORE_set_verify_cb_func is a macro over the field):
 * the field is written at its 0.9.8 place (cache, objs, get_cert_methods, param, verify, verify_cb), and only when a
 * fresh store reads as 0.9.8 makes it (param set, verify and verify_cb empty).
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

typedef struct jihad_x509_store_ctx jihad_x509_store_ctx;
typedef int (*jihad_verify_cb)(int ok, jihad_x509_store_ctx* ctx);

struct jihad_x509_store_098 {
  int cache;
  void* objs;
  void* get_cert_methods;
  void* param;
  int (*verify)(jihad_x509_store_ctx*);
  jihad_verify_cb verify_cb;
};

enum { JIHAD_X509_V_ERR_CERT_NOT_YET_VALID = 9, JIHAD_X509_V_ERR_CERT_HAS_EXPIRED = 10 };

static int jihad_rsl_verify_cb(int ok, jihad_x509_store_ctx* ctx)
{
  static int (*get_error)(jihad_x509_store_ctx*);
  static int (*get_depth)(jihad_x509_store_ctx*);
  if (!get_error) get_error = (int (*)(jihad_x509_store_ctx*))dlsym(RTLD_DEFAULT, "X509_STORE_CTX_get_error");
  if (!get_depth) get_depth = (int (*)(jihad_x509_store_ctx*))dlsym(RTLD_DEFAULT, "X509_STORE_CTX_get_error_depth");
  if (ok || !get_error) return ok;
  const int e = get_error(ctx), d = get_depth ? get_depth(ctx) : -1;
  if (e == JIHAD_X509_V_ERR_CERT_HAS_EXPIRED || e == JIHAD_X509_V_ERR_CERT_NOT_YET_VALID) {
    fprintf(stderr, "[jihad-rsl] a signed library's certificate at depth %d is %s: its dates not held against it\n", d,
            e == JIHAD_X509_V_ERR_CERT_HAS_EXPIRED ? "expired" : "not yet valid");
    return 1;
  }
  fprintf(stderr, "[jihad-rsl] a signed library's certificate at depth %d refused (OpenSSL verify error %d)\n", d, e);
  return ok;
}

static int jihad_called_by_player(const void* ret)
{
  Dl_info info;
  if (!ret || !dladdr(ret, &info) || !info.dli_fname) return 0;
  return strstr(info.dli_fname, "libflashplayer") != NULL;
}

__attribute__((visibility("default")))
void* X509_STORE_new(void)
{
  static void* (*real_new)(void);
  if (!real_new) real_new = (void* (*)(void))dlsym(RTLD_NEXT, "X509_STORE_new");
  if (!real_new) return NULL;
  void* s = real_new();
  if (s && jihad_called_by_player(__builtin_return_address(0))) {
    struct jihad_x509_store_098* st = (struct jihad_x509_store_098*)s;
    if (st->param && !st->verify && !st->verify_cb) {
      st->verify_cb = jihad_rsl_verify_cb;
      fprintf(stderr, "[jihad-rsl] the player's certificate store: an expired certificate is not held against a signed library\n");
    } else {
      fprintf(stderr, "[jihad-rsl] the player's certificate store is not OpenSSL 0.9.8's: left as it is\n");
    }
  }
  return s;
}
