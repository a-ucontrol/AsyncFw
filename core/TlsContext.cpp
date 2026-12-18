/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

#include <atomic>
#include "DataArray.h"
#include "LogStream.h"
#include "TlsContext.h"

#ifdef EXTEND_TLSCONTEXT_TRACE
  #define ENABLE_EXTEND_TRACE
#endif
#include "extend_trace.hpp"

using namespace AsyncFw;

struct TlsContext::Private {
  ~Private() {
    if (ctx) SSL_CTX_free(ctx);
  }

  static const EVP_MD *signDigest(EVP_PKEY *k) { return (EVP_PKEY_is_a(k, "ED25519") || EVP_PKEY_is_a(k, "ED448")) ? nullptr : EVP_sha256(); }
  static int exIdx() {
    static const int idx = SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return idx;
  }

  void createOpenSslContext() {
    ctx = SSL_CTX_new(TLS_method());
    if (ctx) {
      SSL_CTX_set_mode(ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE);
      SSL_CTX_set_ex_data(ctx, exIdx(), this);
    }
  }

  SSL_CTX *ctx = nullptr;

  DataArray key(EVP_PKEY *);
  DataArray certificate(X509 *);
  std::string info(EVP_PKEY *);
  std::string info(X509 *);

  bool verifyPeer = true;
  std::string verifyName;

  int serial = 0;
  std::atomic_int ref {1};
  uint8_t ignoreErrors = 0;
};

DataArray TlsContext::Private::key(EVP_PKEY *_k) {
  BIO *_bio = BIO_new(BIO_s_mem());
  PEM_write_bio_PrivateKey(_bio, _k, nullptr, nullptr, 0, nullptr, nullptr);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return _da;
}

DataArray TlsContext::Private::certificate(X509 *_c) {
  BIO *_bio = BIO_new(BIO_s_mem());
  PEM_write_bio_X509(_bio, _c);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return _da;
}

std::string TlsContext::Private::info(EVP_PKEY *_k) {
  BIO *_bio = BIO_new(BIO_s_mem());
  EVP_PKEY_print_public(_bio, _k, 0, nullptr);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return std::string(_da.view());
}

std::string TlsContext::Private::info(X509 *_c) {
  BIO *_bio = BIO_new(BIO_s_mem());
  X509_print(_bio, _c);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return std::string(_da.view());
}

TlsContext::TlsContext() { private_ = new Private; }

TlsContext::TlsContext(const TlsContext &_d) {
  private_ = _d.private_;
  private_->ref.fetch_add(1, std::memory_order_relaxed);
}

TlsContext::TlsContext(const DataArray &k, const DataArray &c, const DataArrayList &t, const std::string &n, IgnoreErrors ie) : TlsContext() {
  setKey(k);
  setCertificate(c);
  for (const DataArray &_c : t) appendTrusted(_c);
  if (!n.empty()) setVerifyName(n);
  if (ie) setIgnoreErrors(ie);
}

TlsContext::~TlsContext() {
  if (private_->ref.fetch_sub(1, std::memory_order_acq_rel) == 1) delete private_;
}

TlsContext &TlsContext::operator=(const TlsContext &_d) {
  _d.private_->ref.fetch_add(1, std::memory_order_relaxed);
  if (private_->ref.fetch_sub(1, std::memory_order_acq_rel) == 1) delete private_;
  private_ = _d.private_;
  return *this;
}

bool TlsContext::empty() const { return !private_->ctx; }

bool TlsContext::generateKey(int bits) {
  EVP_PKEY *_k = EVP_RSA_gen(bits);
  if (!_k) {
    lsError() << "generate key";
    return false;
  }
  if (!private_->ctx) private_->createOpenSslContext();
  int r = SSL_CTX_use_PrivateKey(private_->ctx, _k);
  EVP_PKEY_free(_k);
  return r == 1;
}

bool TlsContext::generateKey(const std::string &curve) {
  EVP_PKEY *_k = nullptr;
  if (curve == "ED25519" || curve == "ED448") {
    _k = EVP_PKEY_Q_keygen(nullptr, nullptr, curve.c_str());
  } else {
    _k = EVP_EC_gen(curve.c_str());
  }
  if (!_k) {
    lsError() << "generate key" << curve;
    return false;
  }
  if (!private_->ctx) private_->createOpenSslContext();
  int r = SSL_CTX_use_PrivateKey(private_->ctx, _k);
  EVP_PKEY_free(_k);
  return r == 1;
}

bool TlsContext::generateCertificate(const std::vector<std::pair<std::string, std::string>> &subject, const std::string &san, const std::string &ca, int days) {
  EVP_PKEY *_k = SSL_CTX_get0_privatekey(private_->ctx);
  if (!_k) {
    lsError() << "get key";
    return false;
  }
  X509 *_c = X509_new();
  if (!_c) {
    lsError() << "allocate memory";
    return false;
  }
  X509_set_version(_c, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(_c), ++private_->serial);
  time_t now = std::time(nullptr);
  ASN1_TIME_adj(X509_getm_notBefore(_c), now, 0, 0);
  ASN1_TIME_adj(X509_getm_notAfter(_c), now, days, 0);
  X509_set_pubkey(_c, _k);
  const X509_NAME *name = X509_get_subject_name(_c);
  for (const std::pair<std::string, std::string> &_e : subject) { X509_NAME_add_entry_by_txt(const_cast<X509_NAME *>(name), _e.first.c_str(), MBSTRING_ASC, reinterpret_cast<const unsigned char *>(_e.second.c_str()), -1, -1, 0); }
  X509_set_issuer_name(_c, name);
  X509_EXTENSION *ext = nullptr;
  if (!san.empty()) {
    ext = X509V3_EXT_nconf(NULL, NULL, SN_subject_alt_name, san.c_str());
    if (!ext) {
      X509_free(_c);
      lsError() << "build san ext";
      return false;
    }
    if (!X509_add_ext(_c, ext, -1)) {
      X509_EXTENSION_free(ext);
      X509_free(_c);
      lsError() << "add san ext";
      return false;
    }
    X509_EXTENSION_free(ext);
  }
  if (!ca.empty()) {
    ext = X509V3_EXT_nconf(NULL, NULL, SN_basic_constraints, ca.c_str());
    if (!ext) {
      X509_free(_c);
      lsError() << "build ca ext";
      return false;
    }
    if (!X509_add_ext(_c, ext, -1)) {
      X509_EXTENSION_free(ext);
      X509_free(_c);
      lsError() << "add ca ext";
      return false;
    }
    X509_EXTENSION_free(ext);
  }
  if (!X509_sign(_c, _k, Private::signDigest(_k))) {
    lsError() << "signing certificate";
    X509_free(_c);
    return false;
  }
  int r = SSL_CTX_use_certificate(private_->ctx, _c);
  X509_free(_c);
  return r == 1;
}

DataArray TlsContext::generateRequest(const std::vector<std::pair<std::string, std::string>> &subject, const std::string &san, const std::string &extensions) {
  EVP_PKEY *_k = SSL_CTX_get0_privatekey(private_->ctx);
  if (!_k) {
    lsError() << "get key";
    return {};
  }
  X509_REQ *_r = X509_REQ_new();
  if (!_r) {
    lsError() << "allocate memory";
    return {};
  }
  X509_REQ_set_pubkey(_r, _k);
  const X509_NAME *name = X509_REQ_get_subject_name(_r);
  for (const std::pair<std::string, std::string> &_e : subject) { X509_NAME_add_entry_by_txt(const_cast<X509_NAME *>(name), _e.first.c_str(), MBSTRING_ASC, reinterpret_cast<const unsigned char *>(_e.second.c_str()), -1, -1, 0); }
  STACK_OF(X509_EXTENSION) *extlist = sk_X509_EXTENSION_new_null();
  if (!extlist) {
    X509_REQ_free(_r);
    return {};
  }
  X509_EXTENSION *ext_ca = nullptr;
  if (!extensions.empty()) {
    ext_ca = X509V3_EXT_nconf(NULL, NULL, SN_basic_constraints, extensions.c_str());
    if (!ext_ca) {
      sk_X509_EXTENSION_free(extlist);
      X509_REQ_free(_r);
      lsError() << "add ca ext";
      return {};
    };
    sk_X509_EXTENSION_push(extlist, ext_ca);
  }
  X509_EXTENSION *ext_san = nullptr;
  if (!san.empty()) {
    ext_san = X509V3_EXT_nconf(NULL, NULL, SN_subject_alt_name, san.c_str());
    if (!ext_san) {
      if (ext_ca) X509_EXTENSION_free(ext_ca);
      sk_X509_EXTENSION_free(extlist);
      X509_REQ_free(_r);
      lsError() << "add san ext";
      return {};
    };
    sk_X509_EXTENSION_push(extlist, ext_san);
  }
  if (!X509_REQ_add_extensions(_r, extlist)) {
    if (ext_ca) X509_EXTENSION_free(ext_ca);
    if (ext_san) X509_EXTENSION_free(ext_san);
    sk_X509_EXTENSION_free(extlist);
    X509_REQ_free(_r);
    return {};
  }
  sk_X509_EXTENSION_free(extlist);
  if (ext_san) X509_EXTENSION_free(ext_san);
  if (ext_ca) X509_EXTENSION_free(ext_ca);
  if (!X509_REQ_sign(_r, _k, Private::signDigest(_k))) {
    lsError() << "signing certificate";
    X509_REQ_free(_r);
    return {};
  }
  BIO *_bio = BIO_new(BIO_s_mem());
  PEM_write_bio_X509_REQ(_bio, _r);
  X509_REQ_free(_r);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return _da;
}

DataArray TlsContext::signRequest(DataArray &req, int days) {
  EVP_PKEY *_k = SSL_CTX_get0_privatekey(private_->ctx);
  if (!_k) {
    lsError() << "get key";
    return {};
  }
  X509 *_c = SSL_CTX_get0_certificate(private_->ctx);
  if (!_c) {
    lsError() << "get certificate";
    return {};
  }
  X509 *_rc = X509_new();
  if (!_rc) {
    lsError() << "allocate memory";
    return {};
  }
  BIO *_bio = BIO_new_mem_buf(req.data(), req.size());
  X509_REQ *_req = PEM_read_bio_X509_REQ(_bio, nullptr, nullptr, nullptr);
  BIO_free(_bio);
  if (!_req) {
    X509_free(_rc);
    lsError() << "read request";
    return {};
  }
  EVP_PKEY *_rk = X509_REQ_get_pubkey(_req);
  if (!_rk) {
    X509_REQ_free(_req);
    X509_free(_rc);
    lsError() << "read req key";
    return {};
  }
  if (X509_REQ_verify(_req, _rk) != 1) {
    lsError() << "CSR signature verification failed" << allErrorStrings();
    EVP_PKEY_free(_rk);
    X509_REQ_free(_req);
    X509_free(_rc);
    return {};
  }
  X509_set_version(_rc, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(_rc), ++private_->serial);
  time_t now = std::time(nullptr);
  ASN1_TIME_adj(X509_getm_notBefore(_rc), now, 0, 0);
  ASN1_TIME_adj(X509_getm_notAfter(_rc), now, days, 0);
  X509_set_pubkey(_rc, _rk);
  EVP_PKEY_free(_rk);
  X509_set_issuer_name(_rc, X509_get_subject_name(_c));
  X509_set_subject_name(_rc, X509_REQ_get_subject_name(_req));
  STACK_OF(X509_EXTENSION) *extlist = X509_REQ_get_extensions(_req);
  if (!extlist) {
    X509_REQ_free(_req);
    X509_free(_rc);
    return {};
  }
  int _s = sk_X509_EXTENSION_num(extlist);
  for (int i = 0; i < _s; i++) {
    if (!X509_add_ext(_rc, sk_X509_EXTENSION_value(extlist, i), -1)) {
      sk_X509_EXTENSION_pop_free(extlist, X509_EXTENSION_free);
      X509_REQ_free(_req);
      X509_free(_rc);
      return {};
    }
  }
  sk_X509_EXTENSION_pop_free(extlist, X509_EXTENSION_free);
  X509_REQ_free(_req);
  if (!X509_sign(_rc, _k, Private::signDigest(_k))) {
    lsError() << "signing certificate";
    X509_free(_rc);
    return {};
  }
  _bio = BIO_new(BIO_s_mem());
  PEM_write_bio_X509(_bio, _rc);
  X509_free(_rc);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return _da;
}

std::string TlsContext::commonName() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  return commonName(SSL_CTX_get0_certificate(private_->ctx));
}

DataArray TlsContext::key() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  EVP_PKEY *_k = SSL_CTX_get0_privatekey(private_->ctx);
  if (!_k) {
    lsError() << "get key";
    return {};
  }
  return private_->key(_k);
}

DataArray TlsContext::certificate() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  X509 *_c = SSL_CTX_get0_certificate(private_->ctx);
  if (!_c) {
    lsError() << "get certificate";
    return {};
  }
  return private_->certificate(_c);
}

DataArrayList TlsContext::trusted() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  X509_STORE *_store = SSL_CTX_get_cert_store(private_->ctx);
  STACK_OF(X509) *_t = X509_STORE_get1_all_certs(_store);
  int _s = sk_X509_num(_t);
  DataArrayList _l;
  for (int i = 0; i < _s; i++) {
    X509 *_c = sk_X509_value(_t, i);
    _l.push_back(private_->certificate(_c));
    X509_free(_c);
  }
  sk_X509_free(_t);
  return _l;
}

std::string TlsContext::infoKey() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  EVP_PKEY *_k = SSL_CTX_get0_privatekey(private_->ctx);
  if (!_k) {
    lsError() << "get key";
    return {};
  }
  return private_->info(_k);
}

std::string TlsContext::infoCertificate() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  X509 *_c = SSL_CTX_get0_certificate(private_->ctx);
  if (!_c) {
    lsError() << "get certificate";
    return {};
  }
  return private_->info(_c);
}

std::string TlsContext::infoTrusted() const {
  if (!private_->ctx) {
    lsWarning() << "empty";
    return {};
  }
  X509_STORE *_store = SSL_CTX_get_cert_store(private_->ctx);
  STACK_OF(X509) *_t = X509_STORE_get1_all_certs(_store);
  std::string str;
  int _s = sk_X509_num(_t);
  for (int i = 0; i < _s; i++) {
    X509 *_c = sk_X509_value(_t, i);
    str += std::to_string(i + 1) + ". " + private_->info(_c);
    X509_free(_c);
  }
  sk_X509_free(_t);
  return str;
}

int TlsContext::verify(int ok, X509_STORE_CTX *ctx) {
  SSL *ssl = static_cast<SSL *>(X509_STORE_CTX_get_ex_data(ctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
  if (!ssl) {
    lsError() << "get ssl";
    return 0;
  }
  SSL_CTX *ssl_ctx = SSL_get_SSL_CTX(ssl);
  if (!ssl_ctx) {
    lsError() << "get ctx";
    return 0;
  }
  Private *p = static_cast<Private *>(SSL_CTX_get_ex_data(ssl_ctx, Private::exIdx()));
  if (!p) {
    lsError() << "get data";
    return 0;
  }
  if (ok) return ok;
  int _e = X509_STORE_CTX_get_error(ctx);
  if (p->ignoreErrors & 0x01) {
    if (_e == X509_V_ERR_CERT_NOT_YET_VALID) {
      lsWarning("certificate not yet valid");
      return 1;
    }
    if (_e == X509_V_ERR_CERT_HAS_EXPIRED) {
      lsWarning("certificate has expired");
      return 1;
    }
  }
  lsWarning() << _e << X509_verify_cert_error_string(_e);
  return 0;
}

std::string TlsContext::infoKey(const DataArray &key) {
  TlsContext _c;
  if (!_c.setKey(key)) return {};
  return _c.infoKey();
}

std::string TlsContext::infoCertificate(const DataArray &certificate) {
  TlsContext _c;
  if (!_c.setCertificate(certificate)) return {};
  return _c.infoCertificate();
}

std::string TlsContext::infoRequest(const DataArray &request) {
  BIO *_bio = BIO_new_mem_buf(request.data(), request.size());
  X509_REQ *_r = PEM_read_bio_X509_REQ(_bio, NULL, NULL, NULL);
  BIO_free(_bio);
  if (!_r) {
    lsError() << "read request";
    return {};
  }
  _bio = BIO_new(BIO_s_mem());
  X509_REQ_print(_bio, _r);
  X509_REQ_free(_r);
  DataArray _da;
  _da.resize(BIO_ctrl_pending(_bio));
  BIO_read(_bio, _da.data(), _da.size());
  BIO_free(_bio);
  return std::string(_da.view());
}

std::string TlsContext::commonName(X509 *cert) {
  if (!cert) {
    trace() << "null certificate";
    return {};
  }
  const X509_NAME *subject = X509_get_subject_name(cert);
  if (!subject) return {};
  int index = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
  if (index < 0) return {};
  const X509_NAME_ENTRY *entry = X509_NAME_get_entry(subject, index);
  if (!entry) return {};
  const ASN1_STRING *data = X509_NAME_ENTRY_get_data(entry);
  if (!data) return {};
  unsigned char *utf8;
  int len = ASN1_STRING_to_UTF8(&utf8, data);
  if (len < 0) return {};
  std::string result(reinterpret_cast<char *>(utf8), len);
  OPENSSL_free(utf8);
  return result;
}

std::string TlsContext::errorString() { return ERR_error_string(ERR_get_error(), nullptr); }

std::string TlsContext::allErrorStrings() {
  std::string str;
  for (;;) {
    unsigned long _e = ERR_get_error();
    if (!_e) return str;
    if (!str.empty()) str += '\n';
    str += ERR_error_string(_e, nullptr);
  }
  return str;
}

bool TlsContext::verifyPeer() { return private_->verifyPeer; }

void TlsContext::setVerifyPeer(bool enable) { private_->verifyPeer = enable; }

const std::string &TlsContext::verifyName() const { return private_->verifyName; }

void TlsContext::setVerifyName(const std::string &name) { private_->verifyName = name; }

void TlsContext::setIgnoreErrors(IgnoreErrors errors) { private_->ignoreErrors = errors; }

ssl_ctx_st *TlsContext::opensslCtx() const { return private_->ctx; }

bool TlsContext::verifyCertificate() const {
  EVP_PKEY *_k = SSL_CTX_get0_privatekey(private_->ctx);
  if (!_k) {
    lsError() << "get key";
    return false;
  }
  X509 *_c = SSL_CTX_get0_certificate(private_->ctx);
  if (!_c) {
    lsError() << "get certificate";
    return false;
  }
  int r = X509_check_private_key(_c, _k);
  if (r == 1) return true;
  lsError() << LogStream::Color::Red << ERR_error_string(ERR_get_error(), nullptr);
  return false;
}

bool TlsContext::setKey(const DataArray &_da) {
  BIO *_bio = BIO_new_mem_buf(_da.data(), _da.size());
  EVP_PKEY *_k = PEM_read_bio_PrivateKey(_bio, nullptr, nullptr, nullptr);
  BIO_free(_bio);
  if (!_k) return false;
  if (!private_->ctx) private_->createOpenSslContext();
  int r = SSL_CTX_use_PrivateKey(private_->ctx, _k);
  EVP_PKEY_free(_k);
  if (r == 1) return true;
  lsError() << LogStream::Color::Red << ERR_error_string(ERR_get_error(), nullptr);
  return false;
}

bool TlsContext::setCertificate(const DataArray &_da) {
  BIO *_bio = BIO_new_mem_buf(_da.data(), _da.size());
  X509 *_c = PEM_read_bio_X509(_bio, NULL, NULL, NULL);
  BIO_free(_bio);
  if (!_c) {
    lsError() << "read certificate";
    return false;
  }
  if (!private_->ctx) private_->createOpenSslContext();
  int r = SSL_CTX_use_certificate(private_->ctx, _c);
  X509_free(_c);
  if (r == 1) return true;
  lsError() << "set certificate";
  return false;
}

bool TlsContext::appendTrusted(const DataArray &_da) {
  BIO *_bio = BIO_new_mem_buf(_da.data(), _da.size());
  X509 *_c = PEM_read_bio_X509(_bio, NULL, NULL, NULL);
  BIO_free(_bio);
  if (!_c) {
    lsError() << "read certificate";
    return false;
  }
  if (!private_->ctx) private_->createOpenSslContext();
  X509_STORE *_store = SSL_CTX_get_cert_store(private_->ctx);
  int r = X509_STORE_add_cert(_store, _c);
  X509_free(_c);
  if (r == 1) return true;
  lsError() << "add certificate";
  lsError() << LogStream::Color::Red << ERR_error_string(ERR_get_error(), nullptr);
  return false;
}

bool TlsContext::setDefaultVerifyPaths() {
  lsDebug() << X509_get_default_cert_dir() << getenv(X509_get_default_cert_dir_env());
  if (!private_->ctx) private_->createOpenSslContext();
  return SSL_CTX_set_default_verify_paths(private_->ctx);
}

namespace AsyncFw {
LogStream &operator<<(LogStream &log, const TlsContext &v) { return (log << v.infoKey() << std::endl << v.infoCertificate() << std::endl << v.infoTrusted() << std::endl << v.verifyName()); }
}  // namespace AsyncFw
