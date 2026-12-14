/*
Copyright (c) 2019-2027 Alexandr Kuzmuk

This file is part of the AsyncFw project. Licensed under the MIT License.
See {Link: LICENSE file https://mit-license.org} in the project root for full license information.
*/

#pragma once

/** @file Cryptor.h @brief The Cryptor class. */

namespace AsyncFw {
class DataArray;
class DataArrayView;

/** @class Cryptor Cryptor.h <AsyncFw/Cryptor> @brief Utility class providing static interfaces for authenticated symmetric data cryptography (AES-256-GCM).
@details Wraps OpenSSL AEAD cipher primitives into a safe interface operating with DataArray and DataArrayView containers. Generates a random 12-byte IV (nonce) per encryption and appends a 16-byte authentication tag and the IV to the ciphertext (ciphertext || tag || iv).
@par Example
@snippet Cryptor/main.cpp snippet */
class Cryptor {
public:
  /** @brief Encrypts a raw data payload using AES-256-GCM.
  @details Generates a fresh 12-byte random IV, encrypts text, and writes ciphertext || tag (16 bytes) || iv (12 bytes) into ctext. Safe for in-place encryption where text views ctext.
  @param key The 32-byte symmetric encryption key view. @param text The source unencrypted data view. @param ctext Output array where the encrypted payload, authentication tag, and IV will be stored. @return True on success, false if key/input size is invalid or OpenSSL fails. */
  static bool encrypt(const DataArrayView &key, const DataArrayView &text, DataArray &ctext);

  /** @brief Decrypts and authenticates an AES-256-GCM ciphertext produced by encrypt().
  @details Extracts the trailing 12-byte IV and 16-byte authentication tag, verifies authenticity, and writes the recovered plaintext into text only if verification succeeds. Safe for in-place decryption where ctext views text.
  @param key The 32-byte symmetric decryption key view matching the encryption key. @param ctext The input encrypted buffer view (ciphertext || tag || iv). @param text Output array where the verified decrypted data will be stored. Left unchanged on failure. @return True if authentication and decryption succeeded, false otherwise. */
  static bool decrypt(const DataArrayView &key, const DataArrayView &ctext, DataArray &text);
};
}  // namespace AsyncFw
