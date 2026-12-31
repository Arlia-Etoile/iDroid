// SPDX-License-Identifier: GPL-3.0-or-later

// The credential side of the Apple Credential Manager on a Mac: the contexts coreauthd
// makes for an authorization sheet, and whether the password given to one is an
// administrator's. A phone's stand-in (kernel/acm.h, kernel/iokit.cpp) has no credential to
// check: it has no passcode. Apart from the IOKit emulation, so that it can be tested alone
// (tests/host/acmtest.cpp).
//
// What coreauthd sends, after the 8-byte header (integers little-endian). The layouts, the
// seal and the pool come from tiann/iDroid#3998 (LiamJ74), measured there on a phone:
//   0x24, 0x34  makes a context; the answer begins with the 16 bytes that name it;
//   0x02        deletes one: context;
//   0x06, 0x09  take credentials from one: context, ...;
//   0x19        a variable: u32 id. 0x45 is the pool of disposable contexts, u16 words, the
//               first its size: of a pool of none coreauthd takes none, and never gets to
//               the policy;
//   0x29        a context's data: context, u32 type (low half) and property (high half),
//               u8 1 to ask only its size. Type 0x0d is the seed the client seals a password
//               under, 7 the password as it was sealed;
//   0x28        sets it: context, u32 type, u32 length, the data. Type 7 of no bytes takes
//               the password away;
//   0x03        whether a context satisfies a policy: context, the policy's name and its NUL.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "acm.h"
#include "aks_crypto.h"

namespace idroid::acm {

// A binary property list, read in place. Every offset is checked: the files are the guest's.
class Bplist {
 public:
  enum Kind : uint8_t { kInteger = 1, kData = 4, kString = 5, kArray = 0xa, kDict = 0xd };
  struct Object {
    uint8_t kind = 0;
    uint64_t count = 0;  // elements, bytes, or an integer's value
    size_t at = 0;       // where its contents start
  };

  // Opens the list and gives its top object.
  bool open(const uint8_t* data, size_t size, Object& top) {
    if (size < 40 || memcmp(data, "bplist00", 8)) return false;
    const uint8_t* trailer = data + size - 32;
    data_ = data;
    offset_size_ = trailer[6];
    ref_size_ = trailer[7];
    objects_ = number(trailer + 8, 8);
    table_ = number(trailer + 24, 8);
    if (!offset_size_ || offset_size_ > 8 || !ref_size_ || ref_size_ > 8 || table_ > size - 32 ||
        objects_ > (size - 32 - table_) / offset_size_)
      return false;
    return object(number(trailer + 16, 8), top);
  }

  bool element(const Object& array, uint64_t i, Object& out) const {
    return array.kind == kArray && i < array.count &&
           object(number(data_ + array.at + i * ref_size_, ref_size_), out);
  }

  // A dictionary's value for an ASCII key, where it is of the kind wanted.
  bool value(const Object& dict, const char* key, uint8_t kind, Object& out) const {
    if (dict.kind != kDict) return false;
    const size_t length = strlen(key);
    for (uint64_t i = 0; i < dict.count; ++i) {
      Object k;
      if (object(number(data_ + dict.at + i * ref_size_, ref_size_), k) && k.kind == kString &&
          k.count == length && !memcmp(data_ + k.at, key, length))
        return object(number(data_ + dict.at + (dict.count + i) * ref_size_, ref_size_), out) &&
               out.kind == kind;
    }
    return false;
  }

  const uint8_t* bytes(const Object& o) const { return data_ + o.at; }

 private:
  static uint64_t number(const uint8_t* p, size_t size) {
    uint64_t v = 0;
    for (size_t i = 0; i < size; ++i) v = (v << 8) | p[i];
    return v;
  }

  bool object(uint64_t ref, Object& out) const {
    if (ref >= objects_) return false;
    const uint64_t at = number(data_ + table_ + ref * offset_size_, offset_size_);
    if (at < 8 || at >= table_) return false;
    const uint8_t marker = data_[at];
    out.kind = marker >> 4;
    out.at = at + 1;
    out.count = marker & 0xf;
    if (out.kind == kInteger) return integer(at, out.count, out.at);
    if (out.count == 0xf && !integer(out.at, out.count, out.at)) return false;  // it follows
    size_t unit = 1;
    if (out.kind == kArray) unit = ref_size_;
    else if (out.kind == kDict) unit = 2 * ref_size_;
    else if (out.kind != kData && out.kind != kString) return false;
    return out.count <= (table_ - out.at) / unit;
  }

  // The integer whose marker is at `at`: its value, and where what follows it starts.
  bool integer(size_t at, uint64_t& value, size_t& end) const {
    if (at >= table_ || data_[at] >> 4 != kInteger || (data_[at] & 0xf) > 3) return false;
    const size_t size = size_t{1} << (data_[at] & 0xf);
    if (size > table_ - at - 1) return false;
    value = number(data_ + at + 1, size);
    end = at + 1 + size;
    return true;
  }

  const uint8_t* data_ = nullptr;
  size_t offset_size_ = 0, ref_size_ = 0;
  uint64_t objects_ = 0, table_ = 0;
};

// The names in a local group's record (its "users").
inline std::vector<std::string> group_users(const std::vector<uint8_t>& record) {
  std::vector<std::string> names;
  Bplist list;
  Bplist::Object top, users, name;
  if (!list.open(record.data(), record.size(), top) || !list.value(top, "users", Bplist::kArray, users))
    return names;
  for (uint64_t i = 0; list.element(users, i, name); ++i)
    if (name.kind == Bplist::kString)
      names.emplace_back(reinterpret_cast<const char*>(list.bytes(name)), name.count);
  return names;
}

// Whether password is that of a local user's record: its ShadowHashData's
// SALTED-SHA512-PBKDF2, with the limits fwprep's macUserMatchesPassword has.
inline bool record_matches(const std::vector<uint8_t>& record, const std::string& password) {
  Bplist list;
  Bplist::Object top, hashes, blob;
  if (!list.open(record.data(), record.size(), top) ||
      !list.value(top, "ShadowHashData", Bplist::kArray, hashes))
    return false;
  for (uint64_t i = 0; list.element(hashes, i, blob); ++i) {
    Bplist shadow;
    Bplist::Object all, pbkdf2, entropy, salt, iterations;
    if (blob.kind != Bplist::kData || !shadow.open(list.bytes(blob), blob.count, all) ||
        !shadow.value(all, "SALTED-SHA512-PBKDF2", Bplist::kDict, pbkdf2) ||
        !shadow.value(pbkdf2, "entropy", Bplist::kData, entropy) ||
        !shadow.value(pbkdf2, "salt", Bplist::kData, salt) ||
        !shadow.value(pbkdf2, "iterations", Bplist::kInteger, iterations) || !entropy.count ||
        entropy.count > 256 || !salt.count || !iterations.count || iterations.count > 1000000)
      continue;
    uint8_t got[256];
    aks::crypto::pbkdf2_sha512(reinterpret_cast<const uint8_t*>(password.data()), password.size(),
                               shadow.bytes(salt), salt.count,
                               static_cast<uint32_t>(iterations.count), got, entropy.count);
    const bool same = aks::crypto::ct_memeq(got, shadow.bytes(entropy), entropy.count);
    aks::crypto::secure_zero(got, sizeof got);
    if (same) return true;
  }
  return false;
}

// The key a password travels under between a client and coreauthd.
inline void transport_key(const uint8_t seed[kSeedSize], const uint8_t context[kContextIdSize],
                          uint8_t key[32]) {
  constexpr char kInfo[] = "acm_transport";
  aks::crypto::hkdf_sha256_32(seed, kSeedSize, context, kContextIdSize,
                              reinterpret_cast<const uint8_t*>(kInfo), sizeof kInfo - 1, key);
}

// Opens a sealed password: a byte 2, the 16-byte IV, the ciphertext, the 16-byte tag.
inline bool open_password(const uint8_t seed[kSeedSize], const uint8_t context[kContextIdSize],
                          const uint8_t* sealed, size_t size, std::string& password) {
  constexpr size_t kIv = 16, kTag = 16;
  password.clear();
  if (size < 1 + kIv + kTag || sealed[0] != 2) return false;
  const size_t length = size - 1 - kIv - kTag;
  uint8_t key[32];
  transport_key(seed, context, key);
  password.resize(length);
  const bool ok = aks::crypto::aes256_gcm_open(key, sealed + 1, kIv, sealed + 1 + kIv, length,
                                               sealed + size - kTag,
                                               reinterpret_cast<uint8_t*>(password.data()));
  aks::crypto::secure_zero(key, sizeof key);
  if (!ok) password.clear();
  return ok;
}

// The contexts of one process, as only coreauthd gives them passwords. One made in another
// process is not here, and is answered as one that holds nothing.
class Contexts {
 public:
  enum class Answer { kNotMine, kDone, kNoRoom };
  static constexpr size_t kMax = 64;

  // A context was made. Past kMax the oldest goes: its holder is asked again.
  void add(const uint8_t id[kContextIdSize], const uint8_t seed[kSeedSize]) {
    if (contexts_.size() == kMax) remove(contexts_.front());
    Context c;
    memcpy(c.id, id, sizeof c.id);
    memcpy(c.seed, seed, sizeof c.seed);
    contexts_.push_back(std::move(c));
  }

  size_t size() const { return contexts_.size(); }

  // Gives the storage back too.
  void clear() {
    for (auto& c : contexts_) c.forget();
    std::vector<Context>().swap(contexts_);
  }

  // Answers a request (header and all) into out, or leaves it to the common answers.
  // is_admin(password) says whether a password is an administrator's.
  template <typename IsAdmin>
  Answer serve(const uint8_t* in, size_t size, uint32_t room, std::vector<uint8_t>& out,
               IsAdmin&& is_admin) {
    constexpr uint32_t kSeed = 0x0d, kPassword = 7;
    out.clear();
    if (size < kHeaderSize) return Answer::kNotMine;
    const uint8_t command = in[4];
    if (command == 0x19) {
      constexpr uint32_t kDisposablePool = 0x45;
      if (size < kHeaderSize + 4 || aks::crypto::load_le32(in + kHeaderSize) != kDisposablePool)
        return Answer::kNotMine;
      if (room < 2) return Answer::kNoRoom;
      out.assign(room, 0);  // none of them in use
      out[0] = 32;
      return Answer::kDone;
    }
    if (size < kPrefixSize) return Answer::kNotMine;
    if (command == 0x03) {
      // Not satisfied, and no requirement named: coreauthd then asks for the password. The
      // passcode a phone's answer names is one a Mac never has.
      if (!device_owner_policy(in, size)) return Answer::kNotMine;
      if (room < sizeof kSatisfiedEmpty) return Answer::kNoRoom;
      out.assign(room, 0);
      const Context* c = find(in + kHeaderSize);
      const char* policy = reinterpret_cast<const char*>(in) + kPrefixSize;
      if (c && !c->password.empty() && !strcmp(policy, "DeviceOwnerAuthentication")) {
        out.resize(sizeof kSatisfiedEmpty);
        memcpy(out.data(), kSatisfiedEmpty, sizeof kSatisfiedEmpty);
      }
      return Answer::kDone;
    }
    Context* c = find(in + kHeaderSize);
    if (!c) return Answer::kNotMine;
    const uint8_t* body = in + kPrefixSize;
    const size_t left = size - kPrefixSize;
    switch (command) {
      case 0x02:
        remove(*c);
        return Answer::kDone;
      case 0x06: case 0x09:
        c->take_password();
        return Answer::kDone;
      case 0x28: {
        if (left < 8) return Answer::kNotMine;
        const uint32_t type = aks::crypto::load_le32(body), length = aks::crypto::load_le32(body + 4);
        if (length > left - 8) return Answer::kNotMine;
        if (type != kPassword) return Answer::kDone;  // kept by no one: nothing here reads it
        c->take_password();
        std::string password;
        // Kept, still sealed, only where it is an administrator's: coreauthd reads it back
        // for whoever authd gives the password to.
        if (length && open_password(c->seed, c->id, body + 8, length, password) && is_admin(password))
          c->password.assign(body + 8, body + 8 + length);
        aks::crypto::secure_zero(password.data(), password.size());
        return Answer::kDone;
      }
      case 0x29: {
        if (left < 5) return Answer::kNotMine;
        const uint32_t type = aks::crypto::load_le32(body);
        const uint8_t* data = c->seed;
        uint32_t length = kSeedSize;
        if (type == kPassword && !c->password.empty()) {
          data = c->password.data();
          length = static_cast<uint32_t>(c->password.size());
        } else if (type != kSeed) {
          return Answer::kNotMine;
        }
        const bool size_only = body[4] != 0;
        if (room < (size_only ? 4 : length)) return Answer::kNoRoom;
        if (size_only) {
          out.resize(4);
          aks::crypto::store_le32(out.data(), length);
        } else {
          out.assign(data, data + length);
        }
        return Answer::kDone;
      }
      default:
        return Answer::kNotMine;
    }
  }

 private:
  struct Context {
    uint8_t id[kContextIdSize];
    uint8_t seed[kSeedSize];
    std::vector<uint8_t> password;  // sealed, and an administrator's

    void take_password() {
      aks::crypto::secure_zero(password.data(), password.size());
      password.clear();
    }
    void forget() {
      take_password();
      aks::crypto::secure_zero(seed, sizeof seed);
    }
  };

  Context* find(const uint8_t* id) {
    for (auto& c : contexts_)
      if (!memcmp(c.id, id, kContextIdSize)) return &c;
    return nullptr;
  }

  void remove(Context& c) {
    c.forget();
    contexts_.erase(contexts_.begin() + (&c - contexts_.data()));
  }

  std::vector<Context> contexts_;
};

}  // namespace idroid::acm
