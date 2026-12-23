// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 piano-macos contributors.
//
// Host simulation and triage model for:
//   1. homed / CloudKit account info cache resolution & Sandbox MACF denials
//      (NSCocoaErrorDomain Code=4 ENOENT -> Code=513 EPERM) + safe Data repair gate
//   2. XNU CONFIG_VOLFS (/.vol/<fsid>/<ino>) union-mount fallback traversal
//   3. XNU bsd/net/necp.c SIGNING_IDENTIFIER evaluation independent of APP_ID
//   4. Multi-layer Home.app Blank UI & cloudd (-26275) triage classification

#ifndef HOMEKIT_VFS_NECP_MODEL_H_
#define HOMEKIT_VFS_NECP_MODEL_H_

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace piano_homekit {

// ---------------------------------------------------------------------------
// 1. homed / CloudKit Cache Resolution & Safe Data-Volume Repair Guardrails
// ---------------------------------------------------------------------------

struct ProcessSandboxContext {
  std::string process_name;
  std::string signing_id;
  uint32_t uid = 501;
  uint32_t gid = 20;
  std::string home_dir = "/Users/piano";
  std::string darwin_cache_dir = "/private/var/folders/5g/demo/C/homed";
  // Simulates Sandbox.kext MACF evaluation for file-write-create on
  // ~/Library/Caches/CloudKit/<container_dir>/<hash>/FrameworkCaches/CloudKit.
  bool sandbox_allows_willowd_framework_create = false;
  bool sandbox_allows_homed_caches = true;
  bool sandbox_allows_opendirectory_mach = false;
};

struct FsNode {
  bool exists = false;
  bool is_dir = true;
  bool is_symlink = false;
  std::string symlink_target;
  bool on_sealed_system = false;
  bool immutable = false;
  uint32_t uid = 501;
  uint32_t gid = 20;
  uint32_t mode = 0755;
};

struct CacheWriteOutcome {
  int cocoa_code = 0;   // 0 = success, 4 = file not found, 513 = write EPERM
  int posix_errno = 0;  // 0, ENOENT(2), EPERM(1), EROFS(30)
  bool sandbox_denied = false;
  bool fell_back_to_darwin_cache = false;
  std::string target_path;
  std::string detail;
};

struct RepairDecision {
  bool eligible = false;
  bool would_create_dirs = false;
  bool would_fix_ownership = false;
  bool macf_still_blocks_create = false;
  std::string normalized_path;
  std::string reason;
};

inline std::string NormalizePosixPath(const std::string& raw) {
  std::vector<std::string> parts;
  std::stringstream ss(raw);
  std::string item;
  while (std::getline(ss, item, '/')) {
    if (item.empty() || item == ".") {
      continue;
    }
    if (item == "..") {
      if (!parts.empty()) {
        parts.pop_back();
      }
      continue;
    }
    parts.push_back(item);
  }
  std::string out = "/";
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      out += '/';
    }
    out += parts[i];
  }
  return out;
}

inline bool HasDotDotSegment(const std::string& raw) {
  std::stringstream ss(raw);
  std::string item;
  while (std::getline(ss, item, '/')) {
    if (item == "..") {
      return true;
    }
  }
  return false;
}

class CachePolicyEvaluator {
 public:
  std::map<std::string, FsNode> fs;

  static std::string CloudKitAccountCacheDir(const std::string& home,
                                             const std::string& cloudkit_id,
                                             const std::string& account_hash) {
    return NormalizePosixPath(home + "/Library/Caches/CloudKit/" + cloudkit_id +
                              "/" + account_hash + "/FrameworkCaches/CloudKit");
  }

  static bool IsSealedSystemPrefix(const std::string& norm) {
    static const char* const kSealed[] = {
        "/System", "/usr", "/bin", "/sbin", "/Library/Apple", "/private/preboot",
    };
    for (const char* prefix : kSealed) {
      std::string p(prefix);
      if (norm == p || norm.rfind(p + "/", 0) == 0) {
        return true;
      }
    }
    return false;
  }

  static bool IsSafeUserDataRepairPrefix(const std::string& norm,
                                         const std::string& username) {
    if (username.empty() || username.find('/') != std::string::npos ||
        username == "." || username == "..") {
      return false;
    }
    const std::string home_prefix = "/Users/" + username;
    const std::string allowed_1 = home_prefix + "/Library/HomeKit";
    const std::string allowed_2 = home_prefix + "/Library/Caches/com.apple.homed";
    const std::string allowed_3 =
        home_prefix + "/Library/Caches/CloudKit/com.apple.willowd";
    const std::string* allowed[] = {&allowed_1, &allowed_2, &allowed_3};
    for (const std::string* p : allowed) {
      if (norm == *p || norm.rfind(*p + "/", 0) == 0) {
        return true;
      }
    }
    return false;
  }

  CacheWriteOutcome SimulateGlobalAccountCacheWrite(
      const ProcessSandboxContext& ctx,
      const std::string& cloudkit_dir_id,
      const std::string& account_hash) const {
    CacheWriteOutcome out;
    const std::string dir_path =
        CloudKitAccountCacheDir(ctx.home_dir, cloudkit_dir_id, account_hash);
    const std::string file_path = dir_path + "/account_info_cache.plist";
    out.target_path = file_path;

    auto it_dir = fs.find(dir_path);
    const bool dir_exists = (it_dir != fs.end() && it_dir->second.exists && it_dir->second.is_dir);
    if (!dir_exists) {
      // Phase 1: CloudKit tries writing global account info cache -> Code=4 ENOENT(2).
      // Phase 2: NSFileManager attempts createDirectoryAtPath(FrameworkCaches/CloudKit).
      if (IsSealedSystemPrefix(dir_path)) {
        out.cocoa_code = 513;
        out.posix_errno = EROFS;
        out.detail = "Directory missing and target prefix is sealed system volume (EROFS)";
        return out;
      }
      if (cloudkit_dir_id == "com.apple.willowd" &&
          !ctx.sandbox_allows_willowd_framework_create) {
        out.cocoa_code = 513;
        out.posix_errno = EPERM;
        out.sandbox_denied = true;
        out.detail = "Initial open ENOENT (Code=4); recreate blocked by Sandbox file-write-create (EPERM -> Code=513)";
        return out;
      }
      // Check parent directory writability for POSIX DAC.
      const size_t slash = dir_path.find_last_of('/');
      const std::string parent =
          (slash == std::string::npos) ? "/" : dir_path.substr(0, slash);
      const size_t grand_slash = parent.find_last_of('/');
      const std::string grand =
          (grand_slash == std::string::npos) ? "/" : parent.substr(0, grand_slash);
      auto it_grand = fs.find(grand);
      if (it_grand == fs.end() || !it_grand->second.exists) {
        out.cocoa_code = 513;
        out.posix_errno = ENOENT;
        out.detail = "Parent account hash directory missing";
        return out;
      }
      if (it_grand->second.on_sealed_system || it_grand->second.immutable ||
          (ctx.uid != 0 && it_grand->second.uid != ctx.uid &&
           (it_grand->second.mode & 0002) == 0)) {
        out.cocoa_code = 513;
        out.posix_errno = EPERM;
        out.detail = "Parent POSIX ownership/mode/immutable flag denies directory creation";
        return out;
      }
      // Directory creation succeeds in POSIX + Sandbox; file write succeeds.
      out.cocoa_code = 0;
      out.posix_errno = 0;
      out.detail = "Created FrameworkCaches/CloudKit and wrote account info cache";
      return out;
    }

    // Directory already exists: check POSIX DAC and MACF write permission inside existing dir.
    const FsNode& node = it_dir->second;
    if (node.on_sealed_system || node.immutable) {
      out.cocoa_code = 513;
      out.posix_errno = node.on_sealed_system ? EROFS : EPERM;
      out.detail = "Existing cache directory is read-only or immutable";
      return out;
    }
    if (ctx.uid != 0 &&
        ((node.uid == ctx.uid && (node.mode & 0200) == 0) ||
         (node.uid != ctx.uid && (node.mode & 0002) == 0))) {
      out.cocoa_code = 513;
      out.posix_errno = EPERM;
      out.detail = "Existing cache directory lacks POSIX write permission for UID";
      return out;
    }
    if (!ctx.sandbox_allows_willowd_framework_create &&
        cloudkit_dir_id == "com.apple.willowd") {
      // Sandbox profile denies file-write-create of files inside that subpath too.
      out.cocoa_code = 513;
      out.posix_errno = EPERM;
      out.sandbox_denied = true;
      out.detail = "Directory exists on Data, but Sandbox.kext denies file-write-create";
      return out;
    }

    out.cocoa_code = 0;
    out.posix_errno = 0;
    out.detail = "Wrote account info cache file into existing Data directory";
    return out;
  }

  RepairDecision EvaluateDataRepair(const ProcessSandboxContext& ctx,
                                    const std::string& username,
                                    const std::string& raw_target_path) const {
    RepairDecision dec;
    if (raw_target_path.empty() || raw_target_path[0] != '/' ||
        HasDotDotSegment(raw_target_path)) {
      dec.eligible = false;
      dec.reason = "Rejected non-absolute or '..' traversal path";
      return dec;
    }
    const std::string norm = NormalizePosixPath(raw_target_path);
    dec.normalized_path = norm;

    if (IsSealedSystemPrefix(norm)) {
      dec.eligible = false;
      dec.reason = "Refused sealed System/Preboot/usr path";
      return dec;
    }
    if (!IsSafeUserDataRepairPrefix(norm, username)) {
      dec.eligible = false;
      dec.reason = "Path outside allowed ~/Library/{HomeKit,Caches/com.apple.homed,Caches/CloudKit/com.apple.willowd} scope";
      return dec;
    }

    // Refuse any symlink along the checked prefix that points to sealed system or escapes /Users.
    std::string cur;
    std::stringstream ss(norm);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
      if (seg.empty()) {
        continue;
      }
      cur += "/" + seg;
      auto it = fs.find(cur);
      if (it != fs.end() && it->second.is_symlink) {
        const std::string target_norm = NormalizePosixPath(it->second.symlink_target);
        if (IsSealedSystemPrefix(target_norm) ||
            (target_norm.rfind("/Users/" + username + "/", 0) != 0 &&
             target_norm.rfind("/System/Volumes/Data/Users/" + username + "/", 0) != 0)) {
          dec.eligible = false;
          dec.reason = "Refused symlink escaping user Data volume: " + cur;
          return dec;
        }
      }
    }

    auto it = fs.find(norm);
    dec.eligible = true;
    dec.would_create_dirs = (it == fs.end() || !it->second.exists);
    dec.would_fix_ownership =
        (it != fs.end() && it->second.exists &&
         (it->second.uid != ctx.uid || (it->second.mode & 0700) != 0700 ||
          it->second.immutable));
    dec.macf_still_blocks_create = !ctx.sandbox_allows_willowd_framework_create;
    dec.reason = dec.macf_still_blocks_create
                     ? "Safe Data-volume directory repair eligible; note MACF Sandbox profile still blocks file-write-create until kernel/Sandbox/OS profile change"
                     : "Safe Data-volume directory repair eligible";
    return dec;
  }
};

// ---------------------------------------------------------------------------
// 2. XNU CONFIG_VOLFS + CONFIG_UNION_MOUNTS Traversal Model
// ---------------------------------------------------------------------------

class VolfsResolver {
 public:
  static constexpr uint64_t kVirtUnionLowerInoBit = (1ULL << 56);
  static constexpr uint32_t kMntUnion = 0x00000020U;
  static constexpr size_t kMaxPathLen = 1024;

  struct MountNode {
    int32_t volfs_id = 0;
    uint32_t mnt_flag = 0;
    bool supports_vol_groups = false;
    bool hide_lower_enabled = false;
    int32_t virt_lower_volfs_id = 0;    // virt_union_lower_mount() target
    int32_t covered_volfs_id = 0;       // vnode_mount(mp->mnt_vnodecovered)
    int32_t vnode_busy_err = 0;         // simulates vfs_busy(LK_NOWAIT)
    bool has_root_via_vfs_root = true;
    uint64_t root_ino = 2;
    std::map<uint64_t, std::string> paths_by_ino;
  };

  struct ResolveResult {
    int error = 0;
    std::string realpath;
    int32_t resolved_volfs_id = 0;
    uint64_t resolved_ino = 0;
    bool used_vfs_root = false;
    bool traversed_union_covered = false;
    bool traversed_virt_lower = false;
  };

  bool config_volfs_enabled = true;
  bool config_union_mounts_enabled = true;
  std::map<int32_t, MountNode> mounts;

  // Mirrors bsd/vfs/vfs_lookup.c::vfs_getrealpath_with_vp() plus the
  // rebased CONFIG_UNION_MOUNTS `unionget:` covered-mount fallback.
  ResolveResult ResolveVolfsPath(const char* path, size_t bufsize) const {
    ResolveResult res;
    if (!config_volfs_enabled) {
      res.error = ENOENT;
      return res;
    }
    if (path == nullptr) {
      res.error = EINVAL;
      return res;
    }

    char* endptr = nullptr;
    unsigned long id = std::strtoul(path, &endptr, 10);
    if (id == 0 || endptr == path || endptr[0] != '/') {
      res.error = EINVAL;
      return res;
    }
    while (*endptr == '/') {
      ++endptr;
    }
    if (id > 0x7FFFFFFFUL) {
      res.error = ENOENT;
      return res;
    }

    auto mp_it = mounts.find(static_cast<int32_t>(id));
    if (mp_it == mounts.end()) {
      res.error = EINVAL;
      return res;
    }
    const MountNode* mp = &mp_it->second;

    uint64_t ino = 0;
    if (endptr[0] == '@' && (endptr[1] == '\0' || endptr[1] == '/')) {
      ino = 2;
      ++endptr;
    } else {
      char* ino_end = nullptr;
      ino = std::strtoull(endptr, &ino_end, 10);
      endptr = ino_end;
    }

    if (config_union_mounts_enabled) {
      if ((ino & kVirtUnionLowerInoBit) != 0 && mp->hide_lower_enabled &&
          mp->virt_lower_volfs_id != 0) {
        auto low_it = mounts.find(mp->virt_lower_volfs_id);
        if (low_it != mounts.end()) {
          mp = &low_it->second;
          ino &= ~kVirtUnionLowerInoBit;
          res.traversed_virt_lower = true;
          if (mp->vnode_busy_err != 0) {
            res.error = ENOENT;
            return res;
          }
        }
      }
    }

    // unionget: fallback loop with cycle guard (depth <= mounts.size()).
    size_t hops = 0;
    while (true) {
      int error = 0;
      std::string built;
      bool used_root = false;

      if (ino == 2) {
        const bool use_vfs_root = !mp->supports_vol_groups;
        if (use_vfs_root) {
          if (mp->has_root_via_vfs_root) {
            auto pit = mp->paths_by_ino.find(mp->root_ino);
            if (pit != mp->paths_by_ino.end()) {
              built = pit->second;
              used_root = true;
            } else {
              error = ENOENT;
            }
          } else {
            error = ENOENT;
          }
        } else {
          auto pit = mp->paths_by_ino.find(ino);
          if (pit != mp->paths_by_ino.end()) {
            built = pit->second;
          } else {
            error = ENOENT;
          }
        }
      } else {
        auto pit = mp->paths_by_ino.find(ino);
        if (pit != mp->paths_by_ino.end()) {
          built = pit->second;
        } else {
          error = ENOENT;
        }
      }

      if (config_union_mounts_enabled && error == ENOENT &&
          (mp->mnt_flag & kMntUnion) != 0 && mp->covered_volfs_id != 0 &&
          hops < mounts.size()) {
        auto cov_it = mounts.find(mp->covered_volfs_id);
        if (cov_it != mounts.end() && cov_it->second.vnode_busy_err == 0) {
          mp = &cov_it->second;
          res.traversed_union_covered = true;
          ++hops;
          continue;
        }
      }

      if (error != 0) {
        res.error = error;
        return res;
      }

      if (built.size() + 1 > bufsize) {
        res.error = ENOMEM;
        return res;
      }
      if (*endptr != '\0') {
        if (built.size() + std::char_traits<char>::length(endptr) + 1 > kMaxPathLen ||
            built.size() + std::char_traits<char>::length(endptr) + 1 > bufsize) {
          res.error = ENAMETOOLONG;
          return res;
        }
        built += endptr;
      }

      res.error = 0;
      res.realpath = built;
      res.resolved_volfs_id = mp->volfs_id;
      res.resolved_ino = ino;
      res.used_vfs_root = used_root;
      return res;
    }
  }
};

// ---------------------------------------------------------------------------
// 3. XNU bsd/net/necp.c Condition Evaluation & Deduplication Model
// ---------------------------------------------------------------------------

namespace necp_bits {
constexpr uint64_t kAllInterfaces = 1ULL << 0;
constexpr uint64_t kAppId = 1ULL << 1;
constexpr uint64_t kRealAppId = 1ULL << 2;
constexpr uint64_t kSigningIdentifier = 1ULL << 28;        // bit 28 -> mask 0x10000001 w/ ALL_INTERFACES
constexpr uint64_t kDelegateIsPlatformBinary = 1ULL << 29;
}  // namespace necp_bits

enum class NecpResult {
  kPass,
  kSkip,
  kDropOrPrompt,
};

struct NecpKernelPolicy {
  uint32_t order = 0;
  uint64_t condition_mask = 0;
  uint64_t condition_negated_mask = 0;
  uint32_t cond_app_id = 0;
  uint32_t cond_real_app_id = 0;
  std::string cond_signing_identifier;  // non-NULL invariant in necp_policy_apply()
  NecpResult result = NecpResult::kPass;
  uint32_t skip_to_order = 0;
};

struct NecpSocketContext {
  uint32_t app_id = 0;
  uint32_t real_app_id = 0;
  std::string signing_id;
  bool is_platform_binary = false;
  bool all_interfaces = true;
};

class NecpPolicyEngine {
 public:
  // Legacy unpatched bsd/net/necp.c omits NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER check.
  static bool IsPolicyUnnecessaryLegacy(const NecpKernelPolicy& policy,
                                        const NecpKernelPolicy& compared) {
    if (compared.condition_mask != policy.condition_mask ||
        compared.condition_negated_mask != policy.condition_negated_mask) {
      return false;
    }
    if ((compared.condition_mask & necp_bits::kAppId) != 0 &&
        compared.cond_app_id != policy.cond_app_id) {
      return false;
    }
    if ((compared.condition_mask & necp_bits::kRealAppId) != 0 &&
        compared.cond_real_app_id != policy.cond_real_app_id) {
      return false;
    }
    return true;
  }

  // Patched necp.c compares cond_signing_identifier before collapsing policies.
  static bool IsPolicyUnnecessaryPatched(const NecpKernelPolicy& policy,
                                         const NecpKernelPolicy& compared) {
    if (compared.condition_mask != policy.condition_mask ||
        compared.condition_negated_mask != policy.condition_negated_mask) {
      return false;
    }
    if ((compared.condition_mask & necp_bits::kAppId) != 0 &&
        compared.cond_app_id != policy.cond_app_id) {
      return false;
    }
    if ((compared.condition_mask & necp_bits::kSigningIdentifier) != 0 &&
        compared.cond_signing_identifier != policy.cond_signing_identifier) {
      return false;
    }
    if ((compared.condition_mask & necp_bits::kRealAppId) != 0 &&
        compared.cond_real_app_id != policy.cond_real_app_id) {
      return false;
    }
    return true;
  }

  // Mirrors necp_socket_check_policy() BEFORE patch (SIGNING_IDENTIFIER trapped inside APP_ID).
  static bool CheckPolicyLegacy(const NecpKernelPolicy& kp,
                                const NecpSocketContext& sock) {
    if ((kp.condition_mask & necp_bits::kAllInterfaces) != 0 && !sock.all_interfaces) {
      return false;
    }
    if ((kp.condition_mask & necp_bits::kDelegateIsPlatformBinary) != 0) {
      const bool neg = (kp.condition_negated_mask & necp_bits::kDelegateIsPlatformBinary) != 0;
      if (neg ? sock.is_platform_binary : !sock.is_platform_binary) {
        return false;
      }
    }
    if ((kp.condition_mask & necp_bits::kAppId) != 0) {
      const bool neg = (kp.condition_negated_mask & necp_bits::kAppId) != 0;
      if (neg ? (sock.app_id == kp.cond_app_id) : (sock.app_id != kp.cond_app_id)) {
        return false;
      }
      // Bug: SIGNING_IDENTIFIER is ONLY evaluated when APP_ID is present.
      if ((kp.condition_negated_mask & necp_bits::kSigningIdentifier) != 0 ||
          (kp.condition_mask & necp_bits::kSigningIdentifier) != 0) {
        const bool matched =
            !sock.signing_id.empty() && (sock.signing_id == kp.cond_signing_identifier);
        const bool sneg = (kp.condition_negated_mask & necp_bits::kSigningIdentifier) != 0;
        if (sneg ? matched : !matched) {
          return false;
        }
      }
    }
    return true;
  }

  // Mirrors necp_socket_check_policy() AFTER xnu_necp_signing_id_erhai.patch.
  static bool CheckPolicyPatched(const NecpKernelPolicy& kp,
                                 const NecpSocketContext& sock) {
    if ((kp.condition_mask & necp_bits::kAllInterfaces) != 0 && !sock.all_interfaces) {
      return false;
    }
    if ((kp.condition_mask & necp_bits::kDelegateIsPlatformBinary) != 0) {
      const bool neg = (kp.condition_negated_mask & necp_bits::kDelegateIsPlatformBinary) != 0;
      if (neg ? sock.is_platform_binary : !sock.is_platform_binary) {
        return false;
      }
    }
    if ((kp.condition_mask & necp_bits::kAppId) != 0) {
      const bool neg = (kp.condition_negated_mask & necp_bits::kAppId) != 0;
      if (neg ? (sock.app_id == kp.cond_app_id) : (sock.app_id != kp.cond_app_id)) {
        return false;
      }
    }
    if ((kp.condition_mask & necp_bits::kSigningIdentifier) != 0) {
      const bool matched =
          !sock.signing_id.empty() && (sock.signing_id == kp.cond_signing_identifier);
      const bool sneg = (kp.condition_negated_mask & necp_bits::kSigningIdentifier) != 0;
      if (sneg ? matched : !matched) {
        return false;
      }
    }
    return true;
  }

  static NecpResult EvaluateChain(const std::vector<NecpKernelPolicy>& policies,
                                  const NecpSocketContext& sock,
                                  bool patched,
                                  uint32_t* matched_order_out = nullptr) {
    uint32_t min_order = 0;
    for (const auto& p : policies) {
      if (p.order < min_order) {
        continue;
      }
      const bool hit = patched ? CheckPolicyPatched(p, sock) : CheckPolicyLegacy(p, sock);
      if (!hit) {
        continue;
      }
      if (p.result == NecpResult::kSkip) {
        min_order = p.skip_to_order;
        continue;
      }
      if (matched_order_out != nullptr) {
        *matched_order_out = p.order;
      }
      return p.result;
    }
    return NecpResult::kPass;
  }
};

// ---------------------------------------------------------------------------
// 4. Multi-Layer Triage Classifier for Tablet Telemetry
// ---------------------------------------------------------------------------

struct HomeKitTelemetrySnapshot {
  int cloudkit_cocoa_error = 0;            // e.g. 513 on ENOENT->EPERM
  int cloudkit_posix_errno = 0;            // e.g. 1 (EPERM)
  bool sandbox_deny_framework_caches = false;
  bool data_willowd_dir_writable = false;  // Data UID=501 dir exists
  bool opendirectory_conn_invalid = false;
  bool homed_future_wait_stalled = false;
  int cloudd_secitem_error = 0;            // e.g. -26275 (errSecNotAvailable)
  int secd_ks_crypt_error = 0;             // e.g. -536870184 (e00002bc)
  bool necp_signing_id_patched = false;
  bool config_volfs_enabled = false;
  bool kernel_nullfs_enabled = true;
  bool mount_nullfs_userspace_present = false;
  bool macf_homed_sandbox_patched = false;
  int sysctl_piano_ck_sandbox_allow = -1;  // -1 = absent, 0 = off, 1 = on
};

struct TriageFinding {
  std::string layer;
  std::string severity;  // "BLOCKER", "SECONDARY", "INFO"
  bool fixed_by_data_mkdir = false;
  std::string summary;
};

class HomeKitTriageClassifier {
 public:
  static std::vector<TriageFinding> Classify(const HomeKitTelemetrySnapshot& s) {
    std::vector<TriageFinding> out;

    if (s.cloudkit_cocoa_error == 513 || s.sandbox_deny_framework_caches) {
      TriageFinding f;
      f.layer = "VFS/Sandbox";
      f.severity = "BLOCKER";
      // Even when Data parent dirs are writable (vg7_live_fixes2.log:112-117),
      // kernel Sandbox MACF profile still blocks file-write-create unless MACF permits it.
      f.fixed_by_data_mkdir = (!s.sandbox_deny_framework_caches && !s.data_willowd_dir_writable);
      f.summary = s.sandbox_deny_framework_caches
                      ? (s.macf_homed_sandbox_patched
                             ? "Sandbox.kext denied CloudKit cache write despite MACF filter (check security.mac.piano_ck_sandbox_allow or path scope)"
                             : "Sandbox.kext denies file-write-create on ~/Library/Caches/CloudKit/.../FrameworkCaches/CloudKit (Code=4 ENOENT -> Code=513 EPERM; needs xnu_macf_homed_sandbox_m3.patch)")
                      : "CloudKit global account cache Code=513 without observed Sandbox denial (check Data UID/flags)";
      out.push_back(f);
    }

    if (s.opendirectory_conn_invalid || s.homed_future_wait_stalled) {
      TriageFinding f;
      f.layer = "Account/HMDMainDriver";
      f.severity = "BLOCKER";
      f.fixed_by_data_mkdir = false;
      f.summary = "homed CFOpenDirectory invalid / No handles on HMDAccount -> HMDMainDriver parked in HMFFuture wait (Home.app Blank UI)";
      out.push_back(f);
    }

    if (s.cloudd_secitem_error == -26275 || s.secd_ks_crypt_error != 0) {
      TriageFinding f;
      f.layer = "Keychain/SEP";
      f.severity = "BLOCKER";
      f.fixed_by_data_mkdir = false;
      f.summary = "cloudd SecItemAdd -26275 / KeyStoreStandIn SEP/BAA/UKB2 gap blocks CKKS/Manatee/HAP keychain state";
      out.push_back(f);
    }

    if (!s.necp_signing_id_patched) {
      TriageFinding f;
      f.layer = "NECP/LocalNet";
      f.severity = "SECONDARY";
      f.fixed_by_data_mkdir = false;
      f.summary = "Unpatched necp.c skips SIGNING_IDENTIFIER without APP_ID, misrouting platform binaries (homed/rapportd) through 0x4696->0x46a0";
      out.push_back(f);
    }

    if (!s.config_volfs_enabled) {
      TriageFinding f;
      f.layer = "VFS/Volfs";
      f.severity = "SECONDARY";
      f.fixed_by_data_mkdir = false;
      f.summary = "CONFIG_VOLFS disabled in MASTER.arm64.bcm2837; /.vol/<fsid>/<ino> returns ENOENT and MNT_UNION lacks unionget fallback";
      out.push_back(f);
    }

    if (s.kernel_nullfs_enabled && !s.mount_nullfs_userspace_present) {
      TriageFinding f;
      f.layer = "VFS/Nullfs";
      f.severity = "INFO";
      f.fixed_by_data_mkdir = false;
      f.summary = "Kernel nullfs VFS is already registered, while userspace /Library/Filesystems/nullfs.fs/.../mount_nullfs is absent";
      out.push_back(f);
    }

    return out;
  }
};

// ---------------------------------------------------------------------------
// 5. Precision XNU MACF Filter Model (xnu_macf_homed_sandbox_m3.patch)
// ---------------------------------------------------------------------------

class PrecisionMacfHomedSandboxFilter {
 public:
  enum class VType { kVNon, kVReg, kVDir, kVLnk, kVChr };

  static constexpr uint32_t kIsDotDot = 0x00002000U;
  static constexpr int kOCreat = 0x00000200;
  static constexpr int kFRead = 0x00000001;
  static constexpr int kFWrite = 0x00000002;
  static constexpr int kProcInfoCallListPids = 0x1;
  static constexpr int kProcInfoCallPidInfo = 0x2;
  static constexpr size_t kStackPathBufSize = 512;

  struct PolicyStep {
    std::string mpc_name;
    int step_err = 0;
  };

  struct VnodeCreateReq {
    std::string proc_name;
    uint32_t uid = 501;
    std::string dvp_resolved_path;
    bool dvp_isdir = true;
    std::string cnp_name;
    uint32_t cnp_flags = 0;
    VType target_vtype = VType::kVDir;
  };

  struct VnodeOpenReq {
    std::string proc_name;
    uint32_t uid = 501;
    std::string vp_resolved_path;
    bool vp_isreg = true;
    int acc_mode = 0;
  };

  struct ProcInfoReq {
    std::string proc_name;
    uint32_t uid = 501;
    int callnum = kProcInfoCallListPids;
    bool target_is_null = true;
    int flavor = 0;
  };

  int sysctl_piano_ck_sandbox_allow = 1;

  static int MacErrorSelect(int e1, int e2) {
    if (e1 == EDEADLK || e2 == EDEADLK) return EDEADLK;
    if (e1 == EINVAL || e2 == EINVAL) return EINVAL;
    if (e1 == ESRCH || e2 == ESRCH) return ESRCH;
    if (e1 == ENOENT || e2 == ENOENT) return ENOENT;
    if (e1 == EACCES || e2 == EACCES) return EACCES;
    if (e1 == EPERM || e2 == EPERM) return EPERM;
    return e1 != 0 ? e1 : e2;
  }

  static std::string MatchedCloudKitDir(const std::string& proc_name) {
    static const struct {
      const char* proc;
      const char* dir;
    } kAllow[] = {
        {"homed", "com.apple.willowd"},
        {"willowd", "com.apple.willowd"},
        {"suggestd", "com.apple.suggestd"},
        {"donotdisturbd", "com.apple.donotdisturbd"},
        {"findmydevice-us", "com.apple.icloud.findmydeviced"},
        {"findmydevice-user-agent", "com.apple.icloud.findmydeviced"},
    };
    for (const auto& e : kAllow) {
      if (proc_name == e.proc) {
        return e.dir;
      }
    }
    return "";
  }

  static bool IsSafeComponent(const std::string& name) {
    if (name.empty() || name.size() > 255) {
      return false;
    }
    if (name == "." || name == "..") {
      return false;
    }
    if (name.find('/') != std::string::npos ||
        name.find('\0') != std::string::npos) {
      return false;
    }
    return true;
  }

  static bool PathMatchesCachePolicy(const std::string& parent_path,
                                     const std::string& target_name,
                                     const std::string& matched_dir,
                                     bool allow_dir_creation,
                                     VType target_vtype) {
    if (matched_dir.empty() || !IsSafeComponent(target_name)) {
      return false;
    }
    const std::string data_users_prefix = "/System/Volumes/Data/Users/";
    const std::string users_prefix = "/Users/";
    size_t pos = 0;
    if (parent_path.rfind(data_users_prefix, 0) == 0) {
      pos = data_users_prefix.size();
    } else if (parent_path.rfind(users_prefix, 0) == 0) {
      pos = users_prefix.size();
    } else {
      return false;
    }
    size_t slash = parent_path.find('/', pos);
    if (slash == std::string::npos) {
      return false;
    }
    if (!IsSafeComponent(parent_path.substr(pos, slash - pos))) {
      return false;
    }
    pos = slash;

    const std::string ck_subpath = "/Library/Caches/CloudKit/";
    if (parent_path.compare(pos, ck_subpath.size(), ck_subpath) != 0) {
      return false;
    }
    pos += ck_subpath.size();

    if (parent_path.compare(pos, matched_dir.size(), matched_dir) != 0 ||
        pos + matched_dir.size() >= parent_path.size() ||
        parent_path[pos + matched_dir.size()] != '/') {
      return false;
    }
    pos += matched_dir.size() + 1;

    slash = parent_path.find('/', pos);
    const std::string hash_seg = (slash == std::string::npos)
                                     ? parent_path.substr(pos)
                                     : parent_path.substr(pos, slash - pos);
    if (!IsSafeComponent(hash_seg)) {
      return false;
    }
    pos += hash_seg.size();

    if (pos == parent_path.size()) {
      if (!allow_dir_creation) {
        return false;
      }
      if (target_vtype != VType::kVNon && target_vtype != VType::kVDir) {
        return false;
      }
      return target_name == "FrameworkCaches";
    }

    const std::string fw_caches = "/FrameworkCaches";
    if (parent_path.compare(pos, fw_caches.size(), fw_caches) != 0) {
      return false;
    }
    pos += fw_caches.size();

    if (pos == parent_path.size()) {
      if (!allow_dir_creation) {
        return false;
      }
      if (target_vtype != VType::kVNon && target_vtype != VType::kVDir) {
        return false;
      }
      return target_name == "CloudKit";
    }

    const std::string ck_leaf = "/CloudKit";
    if (parent_path.compare(pos, ck_leaf.size(), ck_leaf) != 0) {
      return false;
    }
    pos += ck_leaf.size();

    while (pos < parent_path.size()) {
      if (parent_path[pos] != '/') {
        return false;
      }
      ++pos;
      slash = parent_path.find('/', pos);
      const std::string seg = (slash == std::string::npos)
                                  ? parent_path.substr(pos)
                                  : parent_path.substr(pos, slash - pos);
      if (!IsSafeComponent(seg)) {
        return false;
      }
      pos += seg.size();
    }

    if (allow_dir_creation) {
      return target_vtype == VType::kVNon || target_vtype == VType::kVReg ||
             target_vtype == VType::kVDir;
    }
    return target_vtype == VType::kVReg;
  }

  bool ShouldAllowVnodeCreate(const VnodeCreateReq& req) const {
    if (sysctl_piano_ck_sandbox_allow == 0 || req.uid < 500) {
      return false;
    }
    const std::string matched_dir = MatchedCloudKitDir(req.proc_name);
    if (matched_dir.empty()) {
      return false;
    }
    if (!req.dvp_isdir || (req.cnp_flags & kIsDotDot) != 0 ||
        req.dvp_resolved_path.empty() ||
        req.dvp_resolved_path.size() + 1 > kStackPathBufSize) {
      return false;
    }
    return PathMatchesCachePolicy(req.dvp_resolved_path, req.cnp_name,
                                  matched_dir, true, req.target_vtype);
  }

  bool ShouldAllowVnodeOpen(const VnodeOpenReq& req) const {
    if (sysctl_piano_ck_sandbox_allow == 0 || (req.acc_mode & kOCreat) == 0 ||
        req.uid < 500 || !req.vp_isreg) {
      return false;
    }
    const std::string matched_dir = MatchedCloudKitDir(req.proc_name);
    if (matched_dir.empty() || req.vp_resolved_path.empty() ||
        req.vp_resolved_path.size() + 1 > kStackPathBufSize) {
      return false;
    }
    const size_t last_slash = req.vp_resolved_path.rfind('/');
    if (last_slash == std::string::npos || last_slash == 0) {
      return false;
    }
    return PathMatchesCachePolicy(req.vp_resolved_path.substr(0, last_slash),
                                  req.vp_resolved_path.substr(last_slash + 1),
                                  matched_dir, false, VType::kVReg);
  }

  bool ShouldAllowProcInfo(const ProcInfoReq& req) const {
    if (sysctl_piano_ck_sandbox_allow == 0 || req.uid < 500) {
      return false;
    }
    if (req.callnum != kProcInfoCallListPids || !req.target_is_null) {
      return false;
    }
    return req.proc_name == "homed";
  }

  int EvalVnodeCreate(const VnodeCreateReq& req,
                      const std::vector<PolicyStep>& policies) const {
    int error = 0;
    for (const auto& p : policies) {
      int step_err = p.step_err;
      if (step_err == EPERM && sysctl_piano_ck_sandbox_allow != 0 &&
          p.mpc_name == "Sandbox" && ShouldAllowVnodeCreate(req)) {
        step_err = 0;
      }
      error = MacErrorSelect(step_err, error);
    }
    return error;
  }

  int EvalVnodeOpen(const VnodeOpenReq& req,
                    const std::vector<PolicyStep>& policies) const {
    int error = 0;
    for (const auto& p : policies) {
      int step_err = p.step_err;
      if (step_err == EPERM && sysctl_piano_ck_sandbox_allow != 0 &&
          (req.acc_mode & kOCreat) != 0 && p.mpc_name == "Sandbox" &&
          ShouldAllowVnodeOpen(req)) {
        step_err = 0;
      }
      error = MacErrorSelect(step_err, error);
    }
    return error;
  }

  int EvalProcInfo(const ProcInfoReq& req,
                   const std::vector<PolicyStep>& policies) const {
    int error = 0;
    for (const auto& p : policies) {
      int step_err = p.step_err;
      if (step_err == EPERM && sysctl_piano_ck_sandbox_allow != 0 &&
          p.mpc_name == "Sandbox" && ShouldAllowProcInfo(req)) {
        step_err = 0;
      }
      error = MacErrorSelect(step_err, error);
    }
    return error;
  }
};

}  // namespace piano_homekit

#endif  // HOMEKIT_VFS_NECP_MODEL_H_
