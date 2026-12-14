/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#include <limits>
#include <memory>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include "core/DataArray.h"
#include "core/LogStream.h"

#include "Cryptor.h"

#define keySize 32  // AES-256
#define ivSize 12   // GCM nonce
#define tagSize 16  // GCM authentication tag

using namespace AsyncFw;
using EVP_CIPHER_CTX_free_ptr = std::unique_ptr<EVP_CIPHER_CTX, decltype(&::EVP_CIPHER_CTX_free)>;

bool Cryptor::encrypt(const DataArrayView &key, const DataArrayView &text, DataArray &ctext) {
  if (key.size() != keySize) {
    lsError() << "invalid key size:" << key.size();
    return false;
  }
  if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) - tagSize - ivSize) {
    lsError() << "input size too large:" << text.size();
    return false;
  }

  DataArray iv(static_cast<std::size_t>(ivSize));
  if (RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) {
    lsError("RAND_bytes for iv failed");
    return false;
  }

  EVP_CIPHER_CTX_free_ptr ctx(EVP_CIPHER_CTX_new(), ::EVP_CIPHER_CTX_free);
  if (!ctx) {
    lsError("EVP_CIPHER_CTX_new failed");
    return false;
  }

  if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) {
    lsError("EVP_EncryptInit_ex failed");
    return false;
  }
  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_IVLEN, static_cast<int>(iv.size()), nullptr) != 1) {
    lsError("EVP_CTRL_AEAD_SET_IVLEN failed");
    return false;
  }
  if (EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, reinterpret_cast<const unsigned char *>(key.data()), iv.data()) != 1) {
    lsError("EVP_EncryptInit_ex key/iv failed");
    return false;
  }

  DataArray out(text.size() + tagSize + ivSize);
  int _len1 = 0;
  if (!text.empty()) {
    if (EVP_EncryptUpdate(ctx.get(), out.data(), &_len1, reinterpret_cast<const unsigned char *>(text.data()), static_cast<int>(text.size())) != 1) {
      lsError("EVP_EncryptUpdate failed");
      return false;
    }
  }

  int _len2;
  if (EVP_EncryptFinal_ex(ctx.get(), out.data() + _len1, &_len2) != 1) {
    lsError("EVP_EncryptFinal_ex failed");
    return false;
  }

  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_GET_TAG, static_cast<int>(tagSize), out.data() + _len1 + _len2) != 1) {
    lsError("EVP_CTRL_AEAD_GET_TAG failed");
    return false;
  }

  out.resize(_len1 + _len2 + tagSize);
  out += iv;
  ctext = std::move(out);
  return true;
}

bool Cryptor::decrypt(const DataArrayView &key, const DataArrayView &ctext, DataArray &text) {
  if (key.size() != keySize) {
    lsDebug() << "invalid key size:" << key.size();
    return false;
  }
  if (ctext.size() < tagSize + ivSize) {
    lsDebug() << "ciphertext too short:" << ctext.size();
    return false;
  }
  if (ctext.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    lsDebug() << "ciphertext too large:" << ctext.size();
    return false;
  }

  EVP_CIPHER_CTX_free_ptr ctx(EVP_CIPHER_CTX_new(), ::EVP_CIPHER_CTX_free);
  if (!ctx) {
    lsError("EVP_CIPHER_CTX_new failed");
    return false;
  }

  int _len1 = ctext.size() - tagSize - ivSize;
  const auto *raw = reinterpret_cast<const unsigned char *>(ctext.data());
  const unsigned char *tag = raw + _len1;
  const unsigned char *iv = raw + _len1 + tagSize;

  if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) {
    lsDebug("EVP_DecryptInit_ex failed");
    return false;
  }
  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_IVLEN, static_cast<int>(ivSize), nullptr) != 1) {
    lsDebug("EVP_CTRL_AEAD_SET_IVLEN failed");
    return false;
  }
  if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, reinterpret_cast<const unsigned char *>(key.data()), iv) != 1) {
    lsDebug("EVP_DecryptInit_ex key/iv failed");
    return false;
  }

  DataArray out(static_cast<std::size_t>(_len1));
  if (_len1 > 0) {
    if (EVP_DecryptUpdate(ctx.get(), out.data(), &_len1, raw, _len1) != 1) {
      lsDebug("EVP_DecryptUpdate failed");
      return false;
    }
  }

  if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_TAG, static_cast<int>(tagSize), const_cast<unsigned char *>(tag)) != 1) {
    lsDebug("EVP_CTRL_AEAD_SET_TAG failed");
    return false;
  }

  int _len2;
  if (EVP_DecryptFinal_ex(ctx.get(), out.data() + _len1, &_len2) != 1) {
    lsDebug("GCM authentication failed");
    return false;
  }

  out.resize(_len1 + _len2);
  text = std::move(out);
  return true;
}
