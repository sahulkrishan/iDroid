// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of AppleKeyStore selector 43 reference-key operations (kernel/aks.h):
// create, blob structure & external_data preservation, encrypt/decrypt, wrap/unwrap,
// create-and-encrypt/wrap, delete, class/key mismatch rejection, biometric/passcode/akpu
// policy rejection, and malformed DER bounds checks.
//   scripts/test-host.sh
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "../../kernel/aks.h"

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

namespace {

using namespace idroid::aks;

static uint8_t g_rng_seed = 0x10;
bool fixed_rng(uint8_t* dst, size_t len) {
  for (size_t i = 0; i < len; ++i) dst[i] = static_cast<uint8_t>(g_rng_seed + i);
  g_rng_seed = static_cast<uint8_t>(g_rng_seed + 0x20);
  return true;
}

bool failing_rng(uint8_t*, size_t) { return false; }

std::vector<uint8_t> der_bool(bool b) { return {kTagBool, 1, static_cast<uint8_t>(b ? 0xff : 0x00)}; }

std::vector<uint8_t> der_str(const char* s) {
  std::vector<uint8_t> v;
  write_utf8(v, s);
  return v;
}

std::vector<uint8_t> der_num(int64_t n) {
  std::vector<uint8_t> v;
  write_int(v, n);
  return v;
}

std::vector<uint8_t> der_data(const std::vector<uint8_t>& raw) {
  std::vector<uint8_t> v;
  write_octet(v, raw.data(), raw.size());
  return v;
}

std::vector<uint8_t> make_dict(std::vector<std::pair<const char*, std::vector<uint8_t>>> kvs) {
  std::vector<std::vector<uint8_t>> entries;
  for (const auto& kv : kvs)
    entries.push_back(make_dict_entry(kv.first, kv.second.data(), kv.second.size()));
  std::vector<uint8_t> out;
  write_dict(out, std::move(entries));
  return out;
}

std::vector<uint8_t> make_ed_with_acl(std::vector<uint8_t> acl_der) {
  auto agrp = der_str("com.8bit.bitwarden");
  return make_dict({{"acl", std::move(acl_der)}, {"agrp", std::move(agrp)}});
}

}  // namespace

int main() {
  // Install a deterministic test master key for the ref-key / wrap-key suites below.
  static constexpr uint8_t kTestMasterKey[kMasterKeySize] = {
      0x41, 0x4b, 0x53, 0x5f, 0x54, 0x45, 0x53, 0x54, 0x5f, 0x4d, 0x41, 0x53, 0x54, 0x45, 0x52, 0x5f,
      0x4b, 0x45, 0x59, 0x5f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0xab, 0xcd,
  };
  set_master_key_for_test(kTestMasterKey);

  // 1. Empty-flag ACL ({"dacl": true}) create -> blob inspection -> encrypt -> decrypt -> delete
  const auto empty_acl = make_dict({{"dacl", der_bool(true)}});
  const auto ed_empty = make_ed_with_acl(empty_acl);

  const auto create_req = make_dict({
      {"o", der_str("oc")},
      {"bc", der_num(10)},  // key_class_cku (AfterFirstUnlockThisDeviceOnly)
      {"kt", der_num(0)},   // key_type_sym
      {"ed", ed_empty},
  });
  std::vector<uint8_t> blob;
  check(ref_key_method(0, create_req.data(), create_req.size(), blob, fixed_rng) == kReturnSuccess,
        "create ref-key with empty-flag ACL succeeds");

  // Verify blob structure matches libaks expectations (rk with bc/kt/kv/id + verbatim ed)
  DerView inner_rk, got_ed, got_bc, got_kt, got_kv;
  int64_t bc = -1, kt = -1, kv = -1;
  check(dict_find({blob.data(), blob.size()}, "rk", inner_rk) &&
            dict_find(inner_rk, "bc", got_bc) && read_int(got_bc, bc) && bc == 10 &&
            dict_find(inner_rk, "kt", got_kt) && read_int(got_kt, kt) && kt == 0 &&
            dict_find(inner_rk, "kv", got_kv) && read_int(got_kv, kv) && kv == 1,
        "ref-key blob contains rk with bc=10, kt=0, kv=1");
  check(dict_find({blob.data(), blob.size()}, "ed", got_ed) && got_ed.len == ed_empty.size() &&
            memcmp(got_ed.data, ed_empty.data(), ed_empty.size()) == 0,
        "ref-key blob preserves external_data verbatim");

  // Encrypt a 32-byte bulk key (including long payload > 128 bytes to exercise multi-byte DER lengths)
  std::vector<uint8_t> plaintext(200);
  for (size_t i = 0; i < plaintext.size(); ++i) plaintext[i] = static_cast<uint8_t>(i ^ 0x5a);
  const auto enc_req = make_dict({
      {"o", der_str("oe")},
      {"rk", blob},
      {"d", der_data(plaintext)},
  });
  std::vector<uint8_t> cipher_der;
  check(ref_key_method(0, enc_req.data(), enc_req.size(), cipher_der) == kReturnSuccess,
        "encrypt with empty-flag ref-key succeeds");

  // Verify ciphertext is a valid single DER element (required by aks_ref_key_decrypt)
  DerView cipher_inner;
  const bool cipher_ok = read_exact_tlv({cipher_der.data(), cipher_der.size()}, kTagOctet, cipher_inner) &&
                         cipher_inner.len == kCipherOverhead + plaintext.size();
  check(cipher_ok, "ciphertext is canonical DER OCTET STRING with AEAD overhead");
  check(cipher_ok &&
            memmem(cipher_inner.data, cipher_inner.len, plaintext.data(), plaintext.size()) == nullptr,
        "AEAD ciphertext does not contain plaintext");

  // Decrypt returns DER OCTET STRING containing exact plaintext (decoded by securityd der_decode_plist)
  const auto dec_req = make_dict({
      {"o", der_str("od")},
      {"rk", blob},
      {"d", cipher_der},
  });
  std::vector<uint8_t> plain_der;
  DerView recovered;
  check(ref_key_method(0, dec_req.data(), dec_req.size(), plain_der) == kReturnSuccess &&
            read_exact_tlv({plain_der.data(), plain_der.size()}, kTagOctet, recovered) &&
            recovered.len == plaintext.size() &&
            memcmp(recovered.data, plaintext.data(), plaintext.size()) == 0,
        "decrypt recovers exact plaintext inside DER OCTET STRING");

  // 2. Wrap / unwrap round-trip (no ed, as in ks_crypt_diversify)
  const auto create_no_ed = make_dict({
      {"o", der_str("oc")},
      {"bc", der_num(9)},  // key_class_aku
      {"kt", der_num(0)},
  });
  std::vector<uint8_t> blob2;
  check(ref_key_method(0, create_no_ed.data(), create_no_ed.size(), blob2, fixed_rng) ==
            kReturnSuccess,
        "create ref-key without external_data succeeds");
  const std::vector<uint8_t> symkey = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  const auto wrap_req = make_dict({{"o", der_str("ow")}, {"rk", blob2}, {"d", der_data(symkey)}});
  std::vector<uint8_t> wrapped_der, unwrapped_der;
  check(ref_key_method(0, wrap_req.data(), wrap_req.size(), wrapped_der) == kReturnSuccess,
        "wrap with ref-key succeeds");
  const auto unwrap_req = make_dict({{"o", der_str("ouw")}, {"rk", blob2}, {"d", wrapped_der}});
  check(ref_key_method(0, unwrap_req.data(), unwrap_req.size(), unwrapped_der) == kReturnSuccess &&
            read_exact_tlv({unwrapped_der.data(), unwrapped_der.size()}, kTagOctet, recovered) &&
            recovered.len == symkey.size() && memcmp(recovered.data, symkey.data(), symkey.size()) == 0,
        "unwrap recovers exact key inside DER OCTET STRING");

  // 3. Cross-key mismatch (same class + different class) and class mismatch rejection
  std::vector<uint8_t> same_class_blob;
  check(ref_key_method(0, create_req.data(), create_req.size(), same_class_blob, fixed_rng) ==
            kReturnSuccess,
        "create second ref-key in same protection class succeeds");
  const auto same_class_wrong_key_dec =
      make_dict({{"o", der_str("od")}, {"rk", same_class_blob}, {"d", cipher_der}});
  std::vector<uint8_t> out;
  check(ref_key_method(0, same_class_wrong_key_dec.data(), same_class_wrong_key_dec.size(), out) ==
            kReturnDecodeError,
        "decrypt with different ref-key of same class is rejected with kReturnDecodeError");

  const auto wrong_key_dec = make_dict({{"o", der_str("od")}, {"rk", blob2}, {"d", cipher_der}});
  check(ref_key_method(0, wrong_key_dec.data(), wrong_key_dec.size(), out) == kReturnDecodeError,
        "decrypt with different ref-key of different class is rejected with kReturnDecodeError");

  // Tamper key_class inside ciphertext envelope
  if (cipher_ok) {
    auto tampered_cipher = cipher_der;
    // Envelope starts right after OCTET STRING tag+len; byte +4..+7 of envelope is key_class
    const size_t env_off = static_cast<size_t>(cipher_inner.data - cipher_der.data());
    tampered_cipher[env_off + 4] ^= 0x01;
    const auto class_mismatch_dec =
        make_dict({{"o", der_str("od")}, {"rk", blob}, {"d", tampered_cipher}});
    check(ref_key_method(0, class_mismatch_dec.data(), class_mismatch_dec.size(), out) ==
              kReturnDecodeError,
          "class mismatch in ciphertext envelope is rejected with kReturnDecodeError");
  }

  // Tamper ref-key magic
  auto tampered_blob = blob;
  for (size_t i = 0; i + 4 <= tampered_blob.size(); ++i) {
    uint32_t w = 0;
    memcpy(&w, tampered_blob.data() + i, 4);
    if (w == kRefKeyMagic) {
      tampered_blob[i] ^= 0xff;
      break;
    }
  }
  const auto bad_blob_dec = make_dict({{"o", der_str("od")}, {"rk", tampered_blob}, {"d", cipher_der}});
  check(ref_key_method(0, bad_blob_dec.data(), bad_blob_dec.size(), out) == kReturnDecodeError,
        "tampered ref-key blob magic is rejected");

  // 4. create-and-encrypt (ocwe) and create-and-wrap (ocww): SEQUENCE([OCTET(cipher), OCTET(blob)])
  for (const char* op : {"ocwe", "ocww"}) {
    const auto req = make_dict({
        {"o", der_str(op)},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", ed_empty},
        {"d", der_data(symkey)},
    });
    std::vector<uint8_t> seq_out;
    check(ref_key_method(0, req.data(), req.size(), seq_out, fixed_rng) == kReturnSuccess,
          "combined create-and-crypt succeeds");
    DerView seq_body, c_val, b_val;
    uint8_t t1 = 0, t2 = 0;
    size_t l1 = 0, l2 = 0;
    const bool parsed = read_exact_tlv({seq_out.data(), seq_out.size()}, kTagSeq, seq_body) &&
                        read_tlv(seq_body, t1, c_val, l1) && t1 == kTagOctet &&
                        read_tlv({seq_body.data + l1, seq_body.len - l1}, t2, b_val, l2) &&
                        t2 == kTagOctet && l1 + l2 == seq_body.len;
    check(parsed, "combined output is SEQUENCE(OCTET(cipher), OCTET(blob))");
    if (parsed) {
      std::vector<uint8_t> got_blob(b_val.data, b_val.data + b_val.len);
      std::vector<uint8_t> got_cipher(c_val.data, c_val.data + c_val.len);
      const auto dec = make_dict({{"o", der_str("od")}, {"rk", got_blob}, {"d", got_cipher}});
      check(ref_key_method(0, dec.data(), dec.size(), out) == kReturnSuccess &&
                read_exact_tlv({out.data(), out.size()}, kTagOctet, recovered) &&
                recovered.len == symkey.size() &&
                memcmp(recovered.data, symkey.data(), symkey.size()) == 0,
            "combined output decrypts back to original plaintext");
    }
  }

  // 5. Delete (odel)
  const auto del_req = make_dict({{"o", der_str("odel")}, {"rk", blob}});
  check(ref_key_method(0, del_req.data(), del_req.size(), out) == kReturnSuccess && out.empty(),
        "delete with empty-flag ACL succeeds");

  // 5b. Security der_encode_boolean true (0x01) and OCTET STRING-wrapped external_data
  {
    const std::vector<uint8_t> apple_true = {kTagBool, 1, 0x01};
    const auto apple_ed = make_ed_with_acl(make_dict({{"dacl", apple_true}}));
    const auto wrapped_ed = der_data(apple_ed);
    const auto req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", wrapped_ed},
    });
    std::vector<uint8_t> apple_blob, c, p;
    check(ref_key_method(0, req.data(), req.size(), apple_blob, fixed_rng) == kReturnSuccess,
          "create ref-key with OCTET-wrapped ed and 0x01 bool succeeds");
    DerView got_ed2;
    check(dict_find({apple_blob.data(), apple_blob.size()}, "ed", got_ed2) &&
              got_ed2.len == wrapped_ed.size() &&
              memcmp(got_ed2.data, wrapped_ed.data(), wrapped_ed.size()) == 0,
          "ref-key blob preserves OCTET-wrapped external_data verbatim");
    const auto enc2 = make_dict({{"o", der_str("oe")}, {"rk", apple_blob}, {"d", der_data(symkey)}});
    check(ref_key_method(0, enc2.data(), enc2.size(), c) == kReturnSuccess,
          "encrypt with OCTET-wrapped ed and 0x01 bool succeeds");
    const auto dec2 = make_dict({{"o", der_str("od")}, {"rk", apple_blob}, {"d", c}});
    check(ref_key_method(0, dec2.data(), dec2.size(), p) == kReturnSuccess &&
              read_exact_tlv({p.data(), p.size()}, kTagOctet, recovered) &&
              recovered.len == symkey.size() && memcmp(recovered.data, symkey.data(), symkey.size()) == 0,
          "decrypt with OCTET-wrapped ed and 0x01 bool recovers plaintext");
    const auto bio_wrapped_req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", der_data(make_ed_with_acl(make_dict({{"dacl", make_dict({{"cup", apple_true}})}})))},
    });
    check(ref_key_method(0, bio_wrapped_req.data(), bio_wrapped_req.size(), out, fixed_rng) ==
              kReturnPolicyError,
          "OCTET-wrapped passcode ACL is still refused");
  }

  // 6. Security policy refusals: akpu, passcode (cup), user presence (cpo), biometry (cbio),
  //    companion (cob), app password (prp: true), explicit false
  const auto akpu_req = make_dict({
      {"o", der_str("oc")},
      {"bc", der_num(kKeyClassAkpu)},
      {"kt", der_num(0)},
      {"ed", ed_empty},
  });
  check(ref_key_method(0, akpu_req.data(), akpu_req.size(), out, fixed_rng) == kReturnNotFound,
        "key_class_akpu (WhenPasscodeSetThisDeviceOnly) is refused");

  const auto akpu_gen_req = make_dict({
      {"o", der_str("oc")},
      {"bc", der_num(kKeyClassAkpu | 0x20)},
      {"kt", der_num(0)},
      {"ed", ed_empty},
  });
  check(ref_key_method(0, akpu_gen_req.data(), akpu_gen_req.size(), out, fixed_rng) ==
            kReturnNotFound,
        "key_class_akpu with generation bit is refused");

  const auto cup_acl = make_dict({
      {"oe", der_bool(true)},
      {"od", make_dict({{"cup", der_bool(true)}})},
      {"odel", der_bool(true)},
  });
  const auto cpo_acl = make_dict({
      {"oe", der_bool(true)},
      {"od", make_dict({{"cpo", der_str("DeviceOwnerAuthentication")}})},
      {"odel", der_bool(true)},
  });
  const auto bio_acl = make_dict({
      {"oe", der_bool(true)},
      {"od", make_dict({{"cbio", make_dict({})}})},
      {"odel", der_bool(true)},
  });
  const auto cob_acl = make_dict({
      {"oe", der_bool(true)},
      {"od", make_dict({{"cob", der_bool(true)}})},
      {"odel", der_bool(true)},
  });
  const auto odel_cup_acl = make_dict({
      {"oe", der_bool(true)},
      {"od", der_bool(true)},
      {"odel", make_dict({{"cup", der_bool(true)}})},
  });
  const auto unknown_op_acl = make_dict({
      {"dacl", der_bool(true)},
      {"osgn", der_bool(true)},
  });
  const auto prp_acl = make_dict({
      {"dacl", der_bool(true)},
      {"prp", der_bool(true)},
  });
  const auto prp_only_false_acl = make_dict({{"prp", der_bool(false)}});
  const auto false_acl = make_dict({{"dacl", der_bool(false)}});

  for (const auto& [label, acl] : std::vector<std::pair<const char*, std::vector<uint8_t>>>{
           {"passcode (cup)", cup_acl},
           {"user-presence policy (cpo)", cpo_acl},
           {"biometry (cbio)", bio_acl},
           {"companion (cob)", cob_acl},
           {"protected delete (odel)", odel_cup_acl},
           {"unknown ACL operation (osgn)", unknown_op_acl},
           {"application password (prp)", prp_acl},
           {"prp-only false ACL without op grants", prp_only_false_acl},
           {"explicit false ACL", false_acl},
       }) {
    const auto req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", make_ed_with_acl(acl)},
    });
    const int32_t r = ref_key_method(0, req.data(), req.size(), out, fixed_rng);
    std::string msg = std::string("refuse create for ") + label;
    check(r == kReturnPolicyError, msg.c_str());
  }

  // Empty acl ({}) and {"prp": false, "dacl": true} are both permitted
  for (const auto& [label, acl] : std::vector<std::pair<const char*, std::vector<uint8_t>>>{
           {"empty acl dict ({})", make_dict({})},
           {"prp: false with dacl: true", make_dict({{"prp", der_bool(false)}, {"dacl", der_bool(true)}})},
       }) {
    const auto req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", make_ed_with_acl(acl)},
    });
    std::string msg = std::string("allow create for ") + label;
    check(ref_key_method(0, req.data(), req.size(), out, fixed_rng) == kReturnSuccess, msg.c_str());
  }

  // Non-symmetric key types (anything other than kKeyTypeSym = 0) return kReturnUnsupported.
  for (int64_t bad_kt : {int64_t{-1}, int64_t{1}, int64_t{4}}) {
    const auto kt_create = make_dict({{"o", der_str("oc")}, {"bc", der_num(13)}, {"kt", der_num(bad_kt)}});
    check(ref_key_method(0, kt_create.data(), kt_create.size(), out, fixed_rng) == kReturnUnsupported,
          "non-symmetric key_type create returns kReturnUnsupported");
    const auto kt_ocwe = make_dict({
        {"o", der_str("ocwe")},
        {"bc", der_num(10)},
        {"kt", der_num(bad_kt)},
        {"d", der_data(symkey)},
    });
    check(ref_key_method(0, kt_ocwe.data(), kt_ocwe.size(), out, fixed_rng) == kReturnUnsupported,
          "non-symmetric key_type ocwe returns kReturnUnsupported");
  }

  // Also check decrypt/delete refusal if a pre-existing blob carries a protected ACL or akpu class
  {
    auto craft_blob = [&](int64_t cls, std::vector<uint8_t> ed_val, uint8_t id_fill,
                          int64_t kt = kKeyTypeSym) {
      uint8_t fake_id[kRefKeyIdFieldSize];
      memcpy(fake_id, &kRefKeyMagic, 4);
      memset(fake_id + 4, id_fill, kRefKeyIdSize);
      auto inner = make_dict({{"bc", der_num(cls)},
                              {"kt", der_num(kt)},
                              {"kv", der_num(1)},
                              {"id", der_data(std::vector<uint8_t>(fake_id, fake_id + sizeof fake_id))}});
      return make_dict({{"rk", std::move(inner)}, {"ed", std::move(ed_val)}});
    };
    uint8_t fake_id_raw[kRefKeyIdSize];
    memset(fake_id_raw, 0x33, sizeof fake_id_raw);
    auto bio_ed = make_ed_with_acl(bio_acl);
    auto bio_blob = craft_blob(10, bio_ed, 0x33);
    std::vector<uint8_t> c;
    seal_payload(0, 10, fake_id_raw, {bio_ed.data(), bio_ed.size()}, {symkey.data(), symkey.size()},
                 c, fixed_rng);
    const auto bio_dec = make_dict({{"o", der_str("od")}, {"rk", bio_blob}, {"d", c}});
    check(ref_key_method(0, bio_dec.data(), bio_dec.size(), out) == kReturnPolicyError,
          "decrypt on biometric-ACL blob is refused with kReturnPolicyError");

    auto odel_prot_blob = craft_blob(10, make_ed_with_acl(odel_cup_acl), 0x34);
    const auto prot_del = make_dict({{"o", der_str("odel")}, {"rk", odel_prot_blob}});
    check(ref_key_method(0, prot_del.data(), prot_del.size(), out) == kReturnPolicyError,
          "delete on protected-odel blob is refused with kReturnPolicyError");

    const auto oe_plus_unknown_acl = make_dict({{"oe", der_bool(true)}, {"osgn", der_bool(true)}});
    auto unknown_blob = craft_blob(10, make_ed_with_acl(oe_plus_unknown_acl), 0x37);
    const auto unknown_enc =
        make_dict({{"o", der_str("oe")}, {"rk", unknown_blob}, {"d", der_data(symkey)}});
    check(ref_key_method(0, unknown_enc.data(), unknown_enc.size(), out) == kReturnPolicyError,
          "encrypt on blob with unsupported ACL entry is refused with kReturnPolicyError");

    auto cup_blob = craft_blob(10, make_ed_with_acl(cup_acl), 0x38);
    const auto cup_enc = make_dict({{"o", der_str("oe")}, {"rk", cup_blob}, {"d", der_data(symkey)}});
    check(ref_key_method(0, cup_enc.data(), cup_enc.size(), out) == kReturnPolicyError,
          "encrypt on blob with passcode-protected decrypt ACL is refused with kReturnPolicyError");

    const auto od_only_ed = make_ed_with_acl(make_dict({{"od", der_bool(true)}}));
    for (const char* op : {"ocwe", "ocww"}) {
      const auto req = make_dict({
          {"o", der_str(op)},
          {"bc", der_num(10)},
          {"kt", der_num(0)},
          {"ed", od_only_ed},
          {"d", der_data(symkey)},
      });
      check(ref_key_method(0, req.data(), req.size(), out, fixed_rng) == kReturnPolicyError,
            "combined create-and-crypt refuses ACL lacking oe permission");
    }

    auto prp_only_blob = craft_blob(10, make_ed_with_acl(prp_only_false_acl), 0x3a);
    const auto prp_only_del = make_dict({{"o", der_str("odel")}, {"rk", prp_only_blob}});
    check(ref_key_method(0, prp_only_del.data(), prp_only_del.size(), out) == kReturnPolicyError,
          "delete on prp-only false ACL blob is refused with kReturnPolicyError");

    {
      const auto prp_oe_ed = make_ed_with_acl(make_dict({{"prp", der_bool(false)}, {"oe", der_bool(true)}}));
      uint8_t oe_id_raw[kRefKeyIdSize];
      memset(oe_id_raw, 0x3b, sizeof oe_id_raw);
      auto prp_oe_blob = craft_blob(10, prp_oe_ed, 0x3b);
      std::vector<uint8_t> oe_c;
      seal_payload(0, 10, oe_id_raw, {prp_oe_ed.data(), prp_oe_ed.size()},
                   {symkey.data(), symkey.size()}, oe_c, fixed_rng);
      const auto prp_oe_enc = make_dict({{"o", der_str("oe")}, {"rk", prp_oe_blob}, {"d", der_data(symkey)}});
      check(ref_key_method(0, prp_oe_enc.data(), prp_oe_enc.size(), out) == kReturnSuccess,
            "encrypt succeeds when ACL has prp: false and oe: true");
      const auto prp_oe_dec = make_dict({{"o", der_str("od")}, {"rk", prp_oe_blob}, {"d", oe_c}});
      check(ref_key_method(0, prp_oe_dec.data(), prp_oe_dec.size(), out) == kReturnPolicyError,
            "decrypt fails when ACL has prp: false and oe: true without od or dacl");
    }

    auto akpu_blob = craft_blob(kKeyClassAkpu, ed_empty, 0x35);
    const auto akpu_del = make_dict({{"o", der_str("odel")}, {"rk", akpu_blob}});
    check(ref_key_method(0, akpu_del.data(), akpu_del.size(), out) == kReturnNotFound,
          "delete on akpu blob is refused with kReturnNotFound");

    auto ec_blob = craft_blob(10, ed_empty, 0x39, 4);
    const auto ec_del = make_dict({{"o", der_str("odel")}, {"rk", ec_blob}});
    check(ref_key_method(0, ec_del.data(), ec_del.size(), out) == kReturnUnsupported,
          "delete on non-symmetric key_type blob returns kReturnUnsupported");

    for (int64_t bad_cls : {int64_t{-1}, int64_t{0x100000000ll}}) {
      const auto bad_cls_create = make_dict({
          {"o", der_str("oc")},
          {"bc", der_num(bad_cls)},
          {"kt", der_num(0)},
      });
      check(ref_key_method(0, bad_cls_create.data(), bad_cls_create.size(), out, fixed_rng) ==
                kReturnBadArgument,
            "out-of-range key_class in create returns kReturnBadArgument");
      auto bad_cls_blob = craft_blob(bad_cls, ed_empty, 0x36);
      const auto bad_cls_del = make_dict({{"o", der_str("odel")}, {"rk", bad_cls_blob}});
      check(ref_key_method(0, bad_cls_del.data(), bad_cls_del.size(), out) == kReturnDecodeError,
            "out-of-range key_class in ref-key blob returns kReturnDecodeError");
    }
  }

  // 6b. Duplicate DER keys and conflicting "ed"/"ad" aliases are rejected at every layer
  {
    const auto dup_req = make_dict({
        {"o", der_str("oc")},
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
    });
    check(ref_key_method(0, dup_req.data(), dup_req.size(), out, fixed_rng) == kReturnBadArgument,
          "duplicate key in outer request returns kReturnBadArgument");

    const auto dup_ed = make_dict({
        {"acl", empty_acl},
        {"acl", empty_acl},
    });
    const auto dup_ed_req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", dup_ed},
    });
    check(ref_key_method(0, dup_ed_req.data(), dup_ed_req.size(), out, fixed_rng) ==
              kReturnPolicyInvalid,
          "duplicate key in external_data returns kReturnPolicyInvalid");

    const auto dup_acl = make_dict({
        {"dacl", der_bool(true)},
        {"dacl", der_bool(false)},
    });
    const auto dup_acl_req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", make_ed_with_acl(dup_acl)},
    });
    check(ref_key_method(0, dup_acl_req.data(), dup_acl_req.size(), out, fixed_rng) ==
              kReturnPolicyInvalid,
          "duplicate key in acl dict returns kReturnPolicyInvalid");

    const auto both_ed_ad_req = make_dict({
        {"o", der_str("oc")},
        {"bc", der_num(10)},
        {"kt", der_num(0)},
        {"ed", ed_empty},
        {"ad", ed_empty},
    });
    check(ref_key_method(0, both_ed_ad_req.data(), both_ed_ad_req.size(), out, fixed_rng) ==
              kReturnBadArgument,
          "conflicting ed and ad in create returns kReturnBadArgument");

    uint8_t fake_id[kRefKeyIdFieldSize];
    memcpy(fake_id, &kRefKeyMagic, 4);
    memset(fake_id + 4, 0x44, kRefKeyIdSize);
    auto dup_inner = make_dict({{"bc", der_num(10)},
                                {"bc", der_num(10)},
                                {"kt", der_num(0)},
                                {"kv", der_num(1)},
                                {"id", der_data(std::vector<uint8_t>(fake_id, fake_id + sizeof fake_id))}});
    auto dup_rk_blob = make_dict({{"rk", dup_inner}});
    const auto dup_rk_del = make_dict({{"o", der_str("odel")}, {"rk", dup_rk_blob}});
    check(ref_key_method(0, dup_rk_del.data(), dup_rk_del.size(), out) == kReturnDecodeError,
          "duplicate key in ref-key inner rk returns kReturnDecodeError");

    auto ok_inner = make_dict({{"bc", der_num(10)},
                               {"kt", der_num(0)},
                               {"kv", der_num(1)},
                               {"id", der_data(std::vector<uint8_t>(fake_id, fake_id + sizeof fake_id))}});
    auto conflict_blob = make_dict({{"rk", ok_inner}, {"ed", ed_empty}, {"ad", ed_empty}});
    const auto conflict_del = make_dict({{"o", der_str("odel")}, {"rk", conflict_blob}});
    check(ref_key_method(0, conflict_del.data(), conflict_del.size(), out) == kReturnDecodeError,
          "conflicting ed and ad in ref-key blob returns kReturnDecodeError");

    // Missing or unsupported kv version in inner rk is rejected
    auto no_kv_inner = make_dict({{"bc", der_num(10)},
                                  {"kt", der_num(0)},
                                  {"id", der_data(std::vector<uint8_t>(fake_id, fake_id + sizeof fake_id))}});
    auto no_kv_del = make_dict({{"o", der_str("odel")}, {"rk", make_dict({{"rk", no_kv_inner}})}});
    check(ref_key_method(0, no_kv_del.data(), no_kv_del.size(), out) == kReturnDecodeError,
          "ref-key blob missing kv returns kReturnDecodeError");

    for (int64_t bad_kv : {int64_t{0}, int64_t{2}}) {
      auto bad_kv_inner =
          make_dict({{"bc", der_num(10)},
                     {"kt", der_num(0)},
                     {"kv", der_num(bad_kv)},
                     {"id", der_data(std::vector<uint8_t>(fake_id, fake_id + sizeof fake_id))}});
      auto bad_kv_del = make_dict({{"o", der_str("odel")}, {"rk", make_dict({{"rk", bad_kv_inner}})}});
      check(ref_key_method(0, bad_kv_del.data(), bad_kv_del.size(), out) == kReturnDecodeError,
            "ref-key blob with unsupported kv returns kReturnDecodeError");
    }

    // Boundary check on kMaxDictEntries: a valid create request with 64 entries succeeds;
    // adding one more (65 entries) is rejected with kReturnBadArgument.
    auto make_sized_create = [&](size_t total_entries) {
      std::vector<std::vector<uint8_t>> entries;
      auto op_v = der_str("oc");
      auto bc_v = der_num(10);
      auto kt_v = der_num(0);
      entries.push_back(make_dict_entry("o", op_v.data(), op_v.size()));
      entries.push_back(make_dict_entry("bc", bc_v.data(), bc_v.size()));
      entries.push_back(make_dict_entry("kt", kt_v.data(), kt_v.size()));
      for (size_t i = 3; i < total_entries; ++i) {
        std::string k = "x" + std::to_string(i);
        auto v = der_num(static_cast<int64_t>(i));
        entries.push_back(make_dict_entry(k.c_str(), v.data(), v.size()));
      }
      std::vector<uint8_t> req;
      write_dict(req, std::move(entries));
      return req;
    };
    const auto max_ok_req = make_sized_create(kMaxDictEntries);
    check(ref_key_method(0, max_ok_req.data(), max_ok_req.size(), out, fixed_rng) == kReturnSuccess,
          "valid create DER dict at kMaxDictEntries (64) succeeds");
    const auto oversized_req = make_sized_create(kMaxDictEntries + 1);
    check(ref_key_method(0, oversized_req.data(), oversized_req.size(), out, fixed_rng) ==
              kReturnBadArgument,
          "valid create DER dict above kMaxDictEntries (65) returns kReturnBadArgument");
  }

  // 7. Malformed / truncated DER and unknown operations
  bool all_trunc_bad = true;
  for (size_t sz = 0; sz < create_req.size(); ++sz)
    all_trunc_bad =
        all_trunc_bad && ref_key_method(0, create_req.data(), sz, out, fixed_rng) == kReturnBadArgument;
  check(all_trunc_bad, "every truncated DER request is rejected with kReturnBadArgument");

  const auto unknown_op = make_dict({{"o", der_str("osgn")}});
  check(ref_key_method(0, unknown_op.data(), unknown_op.size(), out) == kReturnUnsupported,
        "unknown ref-key operation returns kReturnUnsupported");

  const auto bad_ed = make_dict({
      {"o", der_str("oc")},
      {"bc", der_num(10)},
      {"kt", der_num(0)},
      {"ed", der_str("not-a-dict")},
  });
  check(ref_key_method(0, bad_ed.data(), bad_ed.size(), out, fixed_rng) == kReturnPolicyInvalid,
        "non-dict external_data returns kReturnPolicyInvalid");

  check(ref_key_method(0, create_req.data(), create_req.size(), out, failing_rng) == kReturnError,
        "RNG failure returns kReturnError");

  // 8. Official cryptographic test vectors (RFC 3394, RFC 5649, RFC 8439)
  {
    // RFC 3394 Section 4.6: Wrap 256 bits of Key Data with a 256-bit KEK
    const uint8_t kek[32] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    };
    const uint8_t pt[32] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };
    const uint8_t want[40] = {
        0x28, 0xc9, 0xf4, 0x04, 0xc4, 0xb8, 0x10, 0xf4, 0xcb, 0xcc, 0xb3, 0x5c, 0xfb, 0x87, 0xf8, 0x26,
        0x3f, 0x57, 0x86, 0xe2, 0xd8, 0x0e, 0xd3, 0x26, 0xcb, 0xc7, 0xf0, 0xe7, 0x1a, 0x99, 0xf4, 0x3b,
        0xfb, 0x98, 0x8b, 0x9b, 0x7a, 0x02, 0xdd, 0x21,
    };
    std::vector<uint8_t> wrapped, unwrapped;
    check(crypto::aes256_kw_wrap(kek, pt, sizeof pt, wrapped) && wrapped.size() == sizeof want &&
              memcmp(wrapped.data(), want, sizeof want) == 0,
          "RFC 3394 AES-256-KW wrap matches official test vector");
    check(crypto::aes256_kw_unwrap(kek, wrapped.data(), wrapped.size(), unwrapped) &&
              unwrapped.size() == sizeof pt && memcmp(unwrapped.data(), pt, sizeof pt) == 0,
          "RFC 3394 AES-256-KW unwrap recovers exact key data");

    // RFC 5649 / NIST SP 800-38F AES-256-KWP known-answer test vectors (independently verified
    // against OpenSSL EVP_aes_256_wrap_pad via Python cryptography) covering both the
    // single-block (<= 8 bytes plaintext) and multi-block (> 8 bytes plaintext) paths.
    const uint8_t kwp_pt_single[7] = {0xc3, 0x7b, 0x7e, 0x64, 0x92, 0x58, 0x43};
    const uint8_t kwp_want_single[16] = {
        0x78, 0x06, 0x50, 0x32, 0x78, 0xf6, 0x66, 0x9d, 0xf0, 0x32, 0x3a, 0x4d, 0x00, 0xb2, 0x3f, 0x48,
    };
    const uint8_t kwp_pt_multi[20] = {
        0xc3, 0x7b, 0x7e, 0x64, 0x92, 0x58, 0x43, 0x40, 0xbe, 0xd1,
        0x22, 0x07, 0x80, 0x89, 0x41, 0x15, 0x50, 0x68, 0xf7, 0x38,
    };
    const uint8_t kwp_want_multi[32] = {
        0x29, 0xb7, 0xfa, 0x19, 0x1c, 0x21, 0x65, 0x68, 0x43, 0x74, 0xee, 0xe9, 0xf7, 0x45, 0x95, 0xe2,
        0xa4, 0x2b, 0xac, 0xe7, 0x5c, 0x42, 0x5b, 0x30, 0x53, 0xef, 0xa2, 0x6f, 0xfe, 0x1b, 0xb3, 0x2f,
    };
    std::vector<uint8_t> kwp_w, kwp_u;
    check(crypto::aes256_kwp_wrap(kek, kwp_pt_single, sizeof kwp_pt_single, kwp_w) &&
              kwp_w.size() == sizeof kwp_want_single &&
              memcmp(kwp_w.data(), kwp_want_single, sizeof kwp_want_single) == 0 &&
              crypto::aes256_kwp_unwrap(kek, kwp_want_single, sizeof kwp_want_single, kwp_u) &&
              kwp_u.size() == sizeof kwp_pt_single &&
              memcmp(kwp_u.data(), kwp_pt_single, sizeof kwp_pt_single) == 0,
          "RFC 5649 AES-256-KWP single-block KAT matches OpenSSL expected ciphertext");
    check(crypto::aes256_kwp_wrap(kek, kwp_pt_multi, sizeof kwp_pt_multi, kwp_w) &&
              kwp_w.size() == sizeof kwp_want_multi &&
              memcmp(kwp_w.data(), kwp_want_multi, sizeof kwp_want_multi) == 0 &&
              crypto::aes256_kwp_unwrap(kek, kwp_want_multi, sizeof kwp_want_multi, kwp_u) &&
              kwp_u.size() == sizeof kwp_pt_multi &&
              memcmp(kwp_u.data(), kwp_pt_multi, sizeof kwp_pt_multi) == 0,
          "RFC 5649 AES-256-KWP multi-block KAT matches OpenSSL expected ciphertext");

    // RFC 5649 AES-256-KWP round-trip for non-block-aligned lengths (1, 7, 8, 13 bytes)
    bool kwp_ok = true;
    for (size_t n : {size_t{1}, size_t{7}, size_t{8}, size_t{13}, size_t{20}}) {
      std::vector<uint8_t> data(n);
      for (size_t i = 0; i < n; ++i) data[i] = static_cast<uint8_t>(0xa0 + i);
      std::vector<uint8_t> w, u;
      kwp_ok = kwp_ok && crypto::aes256_kwp_wrap(kek, data.data(), data.size(), w) &&
               crypto::aes256_kwp_unwrap(kek, w.data(), w.size(), u) && u == data;
    }
    check(kwp_ok, "RFC 5649 AES-256-KWP round-trips arbitrary lengths");

    // RFC 8439 Section 2.8.2: ChaCha20-Poly1305 AEAD official test vector
    const uint8_t cc_key[32] = {
        0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
        0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
    };
    const uint8_t cc_nonce[12] = {0x07, 0x00, 0x00, 0x00, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
    const uint8_t cc_aad[12] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
    const char cc_msg[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    const size_t cc_len = sizeof(cc_msg) - 1;
    const uint8_t want_ct[114] = {
        0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb, 0x7b, 0x86, 0xaf, 0xbc, 0x53, 0xef, 0x7e, 0xc2,
        0xa4, 0xad, 0xed, 0x51, 0x29, 0x6e, 0x08, 0xfe, 0xa9, 0xe2, 0xb5, 0xa7, 0x36, 0xee, 0x62, 0xd6,
        0x3d, 0xbe, 0xa4, 0x5e, 0x8c, 0xa9, 0x67, 0x12, 0x82, 0xfa, 0xfb, 0x69, 0xda, 0x92, 0x72, 0x8b,
        0x1a, 0x71, 0xde, 0x0a, 0x9e, 0x06, 0x0b, 0x29, 0x05, 0xd6, 0xa5, 0xb6, 0x7e, 0xcd, 0x3b, 0x36,
        0x92, 0xdd, 0xbd, 0x7f, 0x2d, 0x77, 0x8b, 0x8c, 0x98, 0x03, 0xae, 0xe3, 0x28, 0x09, 0x1b, 0x58,
        0xfa, 0xb3, 0x24, 0xe4, 0xfa, 0xd6, 0x75, 0x94, 0x55, 0x85, 0x80, 0x8b, 0x48, 0x31, 0xd7, 0xbc,
        0x3f, 0xf4, 0xde, 0xf0, 0x8e, 0x4b, 0x7a, 0x9d, 0xe5, 0x76, 0xd2, 0x65, 0x86, 0xce, 0xc6, 0x4b,
        0x61, 0x16,
    };
    const uint8_t want_tag[16] = {
        0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a, 0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91,
    };
    std::vector<uint8_t> got_ct(cc_len), got_pt(cc_len);
    uint8_t got_tag[16]{};
    crypto::chacha20_poly1305_seal(cc_key, cc_nonce, cc_aad, sizeof cc_aad,
                                   reinterpret_cast<const uint8_t*>(cc_msg), cc_len, got_ct.data(),
                                   got_tag);
    check(memcmp(got_ct.data(), want_ct, cc_len) == 0 && memcmp(got_tag, want_tag, 16) == 0,
          "RFC 8439 ChaCha20-Poly1305 seal matches official test vector");
    check(crypto::chacha20_poly1305_open(cc_key, cc_nonce, cc_aad, sizeof cc_aad, got_ct.data(),
                                         cc_len, got_tag, got_pt.data()) &&
              memcmp(got_pt.data(), cc_msg, cc_len) == 0,
          "RFC 8439 ChaCha20-Poly1305 open verifies and recovers exact plaintext");
    got_tag[0] ^= 0x01;
    check(!crypto::chacha20_poly1305_open(cc_key, cc_nonce, cc_aad, sizeof cc_aad, got_ct.data(),
                                          cc_len, got_tag, got_pt.data()),
          "RFC 8439 ChaCha20-Poly1305 rejects 1-bit tag tamper");
  }

  // 9. Selectors 10/11 (wrap_key / unwrap_key): akpu rejection, handle+class binding, tamper, legacy 'IDKW'
  {
    const uint8_t k32[32] = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
        0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
    };
    std::vector<uint8_t> wrapped, unwrapped;
    check(wrap_key(0, 10, k32, sizeof k32, wrapped) == kReturnSuccess && wrapped.size() == 40,
          "wrap_key 32B produces exact 40B RFC 3394 wrapped key");
    check(memmem(wrapped.data(), wrapped.size(), k32, sizeof k32) == nullptr,
          "wrap_key ciphertext does not leak raw key bytes");
    check(unwrap_key(0, 10, wrapped.data(), wrapped.size(), unwrapped) == kReturnSuccess &&
              unwrapped.size() == sizeof k32 && memcmp(unwrapped.data(), k32, sizeof k32) == 0,
          "unwrap_key recovers exact 32B key for matching handle and class");
    check(unwrap_key(0, 9, wrapped.data(), wrapped.size(), unwrapped) == kReturnBadArgument,
          "unwrap_key rejects wrong key_class");
    check(unwrap_key(-3, 10, wrapped.data(), wrapped.size(), unwrapped) == kReturnBadArgument,
          "unwrap_key rejects wrong keybag_handle");

    auto flipped = wrapped;
    flipped[12] ^= 0x80;
    check(unwrap_key(0, 10, flipped.data(), flipped.size(), unwrapped) == kReturnBadArgument,
          "unwrap_key rejects 1-bit tampered wrapped key");

    // Different master key cannot unwrap
    uint8_t other_mk[kMasterKeySize];
    memcpy(other_mk, kTestMasterKey, sizeof other_mk);
    other_mk[0] ^= 0xff;
    check(unwrap_key(0, 10, wrapped.data(), wrapped.size(), unwrapped, other_mk) == kReturnBadArgument,
          "unwrap_key rejects different installation master key");

    // Boundary check: largest valid envelope (64B plaintext -> 72B wrapped) vs oversized (> 72B)
    uint8_t k64[64];
    for (size_t i = 0; i < sizeof k64; ++i) k64[i] = static_cast<uint8_t>(0x40 + i);
    std::vector<uint8_t> w64, u64;
    check(wrap_key(0, 10, k64, sizeof k64, w64) == kReturnSuccess && w64.size() == 72 &&
              unwrap_key(0, 10, w64.data(), w64.size(), u64) == kReturnSuccess &&
              u64.size() == sizeof k64 && memcmp(u64.data(), k64, sizeof k64) == 0,
          "wrap_key/unwrap_key accepts largest valid 64B key (72B envelope)");
    std::vector<uint8_t> oversized73(73, 0x42), oversized80(80, 0x42);
    check(unwrap_key(0, 10, oversized73.data(), oversized73.size(), u64) == kReturnBadArgument &&
              unwrap_key(0, 10, oversized80.data(), oversized80.size(), u64) == kReturnBadArgument,
          "unwrap_key rejects oversized (>72B) envelopes immediately");

    // kKeyClassAkpu (12, with or without generation bits) rejected in both wrap and unwrap
    check(wrap_key(0, kKeyClassAkpu, k32, sizeof k32, wrapped) == kReturnNotFound,
          "wrap_key rejects kKeyClassAkpu with kReturnNotFound");
    check(wrap_key(0, kKeyClassAkpu | 0x100u, k32, sizeof k32, wrapped) == kReturnNotFound,
          "wrap_key rejects kKeyClassAkpu with generation bits");
    check(unwrap_key(0, kKeyClassAkpu, flipped.data(), flipped.size(), unwrapped) == kReturnNotFound,
          "unwrap_key rejects kKeyClassAkpu with kReturnNotFound");

    // Legacy 'IDKW' plaintext envelope still unwraps for backward compatibility
    std::vector<uint8_t> legacy(8 + 16);
    crypto::store_le32(legacy.data(), kWrappedKeyMagicLegacy);
    crypto::store_le32(legacy.data() + 4, 10);
    memcpy(legacy.data() + 8, k32, 16);
    check(unwrap_key(0, 10, legacy.data(), legacy.size(), unwrapped) == kReturnSuccess &&
              unwrapped.size() == 16 && memcmp(unwrapped.data(), k32, 16) == 0,
          "unwrap_key maintains backward compatibility with legacy IDKW envelopes");
    check(unwrap_key(0, 9, legacy.data(), legacy.size(), unwrapped) == kReturnBadArgument,
          "legacy IDKW unwrap still enforces class match");
  }

  // 10. Selector 43 AEAD binding: keybag_handle, external_data/ACL AAD, ciphertext tamper, legacy 'IDRC'
  {
    // Distinct nonces produce distinct ciphertexts for identical plaintext
    std::vector<uint8_t> c1, c2;
    check(ref_key_method(0, enc_req.data(), enc_req.size(), c1) == kReturnSuccess &&
              ref_key_method(0, enc_req.data(), enc_req.size(), c2) == kReturnSuccess && c1 != c2,
          "selector 43 encrypt uses fresh random nonces per call");

    // Decrypting under a different keybag handle fails authentication
    check(ref_key_method(-3, dec_req.data(), dec_req.size(), out) == kReturnDecodeError,
          "selector 43 decrypt rejects mismatched keybag_handle");

    // Tampering external_data (e.g. changing agrp in stored blob) fails AAD authentication
    auto tampered_ed_blob = blob;
    const char* agrp_needle = "com.8bit.bitwarden";
    if (void* hit = memmem(tampered_ed_blob.data(), tampered_ed_blob.size(), agrp_needle, strlen(agrp_needle))) {
      static_cast<uint8_t*>(hit)[0] = 'X';
    }
    const auto tampered_ed_dec = make_dict({{"o", der_str("od")}, {"rk", tampered_ed_blob}, {"d", cipher_der}});
    check(ref_key_method(0, tampered_ed_dec.data(), tampered_ed_dec.size(), out) == kReturnDecodeError,
          "selector 43 decrypt rejects tampered external_data via AAD");

    // Flipping 1 bit in ciphertext body or tag fails authentication
    auto tampered_ct = cipher_der;
    tampered_ct.back() ^= 0x01;
    const auto tampered_ct_dec = make_dict({{"o", der_str("od")}, {"rk", blob}, {"d", tampered_ct}});
    check(ref_key_method(0, tampered_ct_dec.data(), tampered_ct_dec.size(), out) == kReturnDecodeError,
          "selector 43 decrypt rejects 1-bit tampered AEAD tag");

    // Legacy 'IDRC' plaintext envelope still decrypts seamlessly
    ParsedRefKey parsed_rk;
    check(parse_ref_key_blob({blob.data(), blob.size()}, parsed_rk) == kReturnSuccess,
          "parse_ref_key_blob for legacy IDRC test");
    std::vector<uint8_t> legacy_env(kLegacyCipherHeaderSize + symkey.size());
    crypto::store_le32(legacy_env.data(), kRefCipherMagicLegacy);
    crypto::store_le32(legacy_env.data() + 4, static_cast<uint32_t>(parsed_rk.key_class));
    memcpy(legacy_env.data() + 8, parsed_rk.key_id, kRefKeyIdSize);
    memcpy(legacy_env.data() + kLegacyCipherHeaderSize, symkey.data(), symkey.size());
    const auto legacy_dec =
        make_dict({{"o", der_str("od")}, {"rk", blob}, {"d", der_data(legacy_env)}});
    check(ref_key_method(0, legacy_dec.data(), legacy_dec.size(), out) == kReturnSuccess &&
              read_exact_tlv({out.data(), out.size()}, kTagOctet, recovered) &&
              recovered.len == symkey.size() && memcmp(recovered.data, symkey.data(), symkey.size()) == 0,
          "selector 43 maintains backward compatibility with legacy IDRC envelopes");
  }

  // 11. Persistent host-side master key store (<home>/aks.key, mode 0600, outside rootfs)
  {
    const char* tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
    auto make_home = [&](const char* tag) {
      char buf[256];
      snprintf(buf, sizeof buf, "%s/%s.XXXXXX", tmp, tag);
      char* d = mkdtemp(buf);
      if (!d) {
        perror("mkdtemp");
        exit(2);
      }
      return std::string(d);
    };
    const std::string home1 = make_home("akstest-h1");
    const std::string home2 = make_home("akstest-h2");
    const std::string root1 = home1 + "/root";
    const std::string root2 = home2 + "/root";
    mkdir(root1.c_str(), 0755);
    mkdir(root2.c_str(), 0755);

    bool created = false;
    check(init_master_key(root1.c_str(), nullptr, default_random, &created) && master_key_ready() && created,
          "init_master_key creates persistent host-side aks.key");
    struct stat st{};
    const std::string key1_path = home1 + "/aks.key";
    check(stat(key1_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600 && st.st_size == 32,
          "aks.key exists outside guest root with mode 0600 and size 32");

    std::vector<uint8_t> w1, u1;
    check(wrap_key(0, 10, symkey.data(), symkey.size(), w1) == kReturnSuccess,
          "wrap_key succeeds with persisted home1 master key");

    // Reloading same home via equivalent guest-root paths (e.g. root/.) loads identical key outside root
    const std::string root1_dot = root1 + "/.";
    check(init_master_key(root1_dot.c_str(), nullptr, default_random, &created) && master_key_ready() && !created,
          "init_master_key canonicalizes root/. to same parent home outside root");
    check(stat((root1 + "/aks.key").c_str(), &st) != 0 &&
              unwrap_key(0, 10, w1.data(), w1.size(), u1) == kReturnSuccess && u1 == symkey,
          "canonicalized root/. never creates aks.key inside root and unwraps home1 key");

    // Reloading same home loads identical key and unwraps previously wrapped key
    check(init_master_key(root1.c_str(), nullptr, default_random, &created) && master_key_ready() && !created,
          "init_master_key reloads existing aks.key without recreating");
    check(unwrap_key(0, 10, w1.data(), w1.size(), u1) == kReturnSuccess && u1 == symkey,
          "reloaded home1 master key unwraps key from previous boot");

    // Separate installation home2 gets a distinct master key that cannot unwrap home1 keys
    check(init_master_key(root2.c_str(), nullptr, default_random, &created) && master_key_ready() && created,
          "separate installation home2 creates its own aks.key");
    check(unwrap_key(0, 10, w1.data(), w1.size(), u1) == kReturnBadArgument,
          "home2 master key cannot unwrap home1 wrapped key");

    // Scratch mode reuses existing home1/aks.key read-only; when absent writes into scratch dir
    const std::string scratch_dir = make_home("akstest-scratch");
    check(init_master_key(root1.c_str(), scratch_dir.c_str(), default_random, &created) &&
              master_key_ready() && !created,
          "scratch mode reuses existing home1 aks.key");
    check(unwrap_key(0, 10, w1.data(), w1.size(), u1) == kReturnSuccess && u1 == symkey,
          "scratch mode unwraps home1 key via existing home1 aks.key");
    const std::string home3 = make_home("akstest-h3");
    const std::string root3 = home3 + "/root";
    mkdir(root3.c_str(), 0755);
    check(init_master_key(root3.c_str(), scratch_dir.c_str(), default_random, &created) &&
              master_key_ready() && created,
          "scratch mode persists key in scratch dir when home has no aks.key");
    check(stat((home3 + "/aks.key").c_str(), &st) != 0 && stat((scratch_dir + "/aks.key").c_str(), &st) == 0,
          "scratch mode does not create aks.key in home3");

    // Malformed existing aks.key (e.g. accidental trailing byte) is preserved intact and refuses sealing
    {
      const std::string bad_home = make_home("akstest-malformed");
      const std::string bad_root = bad_home + "/root";
      mkdir(bad_root.c_str(), 0755);
      const std::string bad_key_path = bad_home + "/aks.key";
      std::vector<uint8_t> bad_bytes(33, 0x5a);
      bad_bytes[32] = 0x0a;
      int bfd = open(bad_key_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
      check(bfd >= 0 && write(bfd, bad_bytes.data(), bad_bytes.size()) == 33, "write 33-byte malformed aks.key");
      if (bfd >= 0) close(bfd);
      check(!init_master_key(bad_root.c_str()) && !master_key_ready(),
            "malformed aks.key fails init cleanly without replacing file");
      check(!init_master_key(bad_root.c_str(), scratch_dir.c_str()) && !master_key_ready(),
            "malformed home aks.key also fails scratch init without ignoring file");
      std::vector<uint8_t> after_bytes(33, 0);
      int rfd = open(bad_key_path.c_str(), O_RDONLY | O_CLOEXEC);
      ssize_t rn = rfd >= 0 ? read(rfd, after_bytes.data(), after_bytes.size()) : -1;
      if (rfd >= 0) close(rfd);
      check(rn == 33 && after_bytes == bad_bytes,
            "malformed aks.key original bytes remain completely intact");
      std::error_code bec;
      std::filesystem::remove_all(bad_home, bec);
    }

    // Injected directory-sync failure after rename keeps sealing disabled on initial creation
    // AND on subsequent normal / scratch retries until directory sync succeeds.
    {
      static bool g_fail_sync = false;
      auto injected_sync = [](const std::string& dir) -> bool {
        if (g_fail_sync) {
          errno = EIO;
          return false;
        }
        return key_store::fsync_dir(dir);
      };
      const std::string sync_home = make_home("akstest-dirsync");
      const std::string sync_root = sync_home + "/root";
      mkdir(sync_root.c_str(), 0755);
      g_fail_sync = true;
      check(!init_master_key(sync_root.c_str(), nullptr, default_random, &created, injected_sync) &&
                !master_key_ready(),
            "dir-sync failure after rename leaves master_key_ready false");
      check(stat((sync_home + "/aks.key").c_str(), &st) == 0 && st.st_size == 32,
            "aks.key became visible on disk after rename before dir-sync failed");
      check(!init_master_key(sync_root.c_str(), nullptr, default_random, &created, injected_sync) &&
                !master_key_ready(),
            "subsequent normal retry still fails while dir-sync fails");
      check(!init_master_key(sync_root.c_str(), scratch_dir.c_str(), default_random, &created, injected_sync) &&
                !master_key_ready(),
            "subsequent scratch retry still fails while dir-sync fails");
      std::vector<uint8_t> refused;
      check(wrap_key(0, 10, symkey.data(), symkey.size(), refused) == kReturnError,
            "wrap_key refuses sealing until dir-sync succeeds");
      g_fail_sync = false;
      check(init_master_key(sync_root.c_str(), nullptr, default_random, &created, injected_sync) &&
                master_key_ready() && !created,
            "retry once dir-sync succeeds loads existing key and enables sealing");
      std::vector<uint8_t> ws, us;
      check(wrap_key(0, 10, symkey.data(), symkey.size(), ws) == kReturnSuccess &&
                unwrap_key(0, 10, ws.data(), ws.size(), us) == kReturnSuccess && us == symkey,
            "sealing and unwrapping succeed after dir-sync recovery");
      std::error_code sec;
      std::filesystem::remove_all(sync_home, sec);
    }

    // Unreadable existing aks.key (chmod 0000) is preserved and refuses sealing
    if (geteuid() != 0) {
      check(chmod(key1_path.c_str(), 0000) == 0, "chmod 0000 aks.key");
      check(!init_master_key(root1.c_str()) && !master_key_ready(),
            "unreadable aks.key fails init cleanly without replacing file");
      std::vector<uint8_t> refused;
      check(wrap_key(0, 10, symkey.data(), symkey.size(), refused) == kReturnError,
            "wrap_key refuses to seal without a persisted master key");
      check(chmod(key1_path.c_str(), 0600) == 0, "restore 0600 aks.key");
      check(init_master_key(root1.c_str()) && master_key_ready() &&
                unwrap_key(0, 10, w1.data(), w1.size(), u1) == kReturnSuccess && u1 == symkey,
            "unreadable aks.key was preserved intact");
    }

    // Read-only home directory fails persistence and refuses ephemeral sealing
    if (geteuid() != 0) {
      const std::string ro_home = make_home("akstest-ro");
      const std::string ro_root = ro_home + "/root";
      mkdir(ro_root.c_str(), 0755);
      check(chmod(ro_home.c_str(), 0555) == 0, "chmod 0555 ro_home");
      check(!init_master_key(ro_root.c_str()) && !master_key_ready(),
            "read-only home fails init_master_key cleanly");
      std::vector<uint8_t> refused;
      check(wrap_key(0, 10, symkey.data(), symkey.size(), refused) == kReturnError,
            "wrap_key refuses ephemeral sealing on persistence failure");
      chmod(ro_home.c_str(), 0755);
      std::error_code ec;
      std::filesystem::remove_all(ro_home, ec);
    }

    // Concurrent first initialization across two processes converges on one aks.key
    {
      const std::string race_home = make_home("akstest-race");
      const std::string race_root = race_home + "/root";
      mkdir(race_root.c_str(), 0755);
      int p1[2], p2[2], go[2];
      if (pipe(p1) == 0 && pipe(p2) == 0 && pipe(go) == 0) {
        auto spawn_init = [&](int out_fd) {
          pid_t pid = fork();
          if (pid == 0) {
            close(go[1]);
            char b = 0;
            (void)read(go[0], &b, 1);
            close(go[0]);
            uint8_t msg[33]{};
            msg[0] = init_master_key(race_root.c_str()) ? 1 : 0;
            if (msg[0]) memcpy(msg + 1, g_master_key, 32);
            (void)write(out_fd, msg, sizeof msg);
            close(out_fd);
            _exit(0);
          }
          return pid;
        };
        pid_t c1 = spawn_init(p1[1]);
        pid_t c2 = spawn_init(p2[1]);
        close(p1[1]);
        close(p2[1]);
        close(go[0]);
        close(go[1]);
        uint8_t m1[33]{}, m2[33]{};
        ssize_t r1 = read(p1[0], m1, sizeof m1);
        ssize_t r2 = read(p2[0], m2, sizeof m2);
        close(p1[0]);
        close(p2[0]);
        int st1 = 0, st2 = 0;
        if (c1 > 0) waitpid(c1, &st1, 0);
        if (c2 > 0) waitpid(c2, &st2, 0);
        check(init_master_key(race_root.c_str()) && r1 == 33 && r2 == 33 && m1[0] == 1 && m2[0] == 1 &&
                  memcmp(m1 + 1, m2 + 1, 32) == 0 && memcmp(m1 + 1, g_master_key, 32) == 0,
              "concurrent first init_master_key converges on identical persisted key");
      }
      std::error_code ec;
      std::filesystem::remove_all(race_home, ec);
    }

    std::error_code ec;
    std::filesystem::remove_all(home1, ec);
    std::filesystem::remove_all(home2, ec);
    std::filesystem::remove_all(home3, ec);
    std::filesystem::remove_all(scratch_dir, ec);
  }

  if (failures) {
    fprintf(stderr, "akstest: %d failed\n", failures);
    return 1;
  }
  printf("akstest: all ok\n");
}
