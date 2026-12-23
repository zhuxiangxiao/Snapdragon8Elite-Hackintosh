// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 piano-macos contributors.
//
// Host unit tests verifying:
//   1. homed / CloudKit account info cache resolution & Sandbox Code=4->513 RCA
//   2. Safe Data-only repair prefix and symlink/traversal guardrails
//   3. XNU CONFIG_VOLFS + CONFIG_UNION_MOUNTS `unionget:` fallback traversal
//   4. XNU bsd/net/necp.c SIGNING_IDENTIFIER evaluation independent of APP_ID
//   5. Multi-layer v13.19 telemetry triage classification

#include "homekit_vfs_necp_model.h"

#include <cerrno>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace piano_homekit;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                     \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::fprintf(stderr, "FAIL %s:%d: expected true: %s\n", __FILE__,       \
                   __LINE__, #cond);                                          \
      ++g_failures;                                                           \
    }                                                                         \
  } while (0)

#define EXPECT_EQ(actual, expected)                                           \
  do {                                                                        \
    const auto a_ = (actual);                                                 \
    const auto e_ = (expected);                                               \
    if (!(a_ == e_)) {                                                        \
      std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__,      \
                   #actual, #expected);                                       \
      ++g_failures;                                                           \
    }                                                                         \
  } while (0)

void TestHomedCloudKitSandboxDenialAndDacContrast() {
  CachePolicyEvaluator eval;
  const std::string hash = "99a78ea4d1a875fa234106c419e53ee00755ed24";
  const std::string willowd_hash =
      "/Users/piano/Library/Caches/CloudKit/com.apple.willowd/" + hash;
  const std::string fw_ck = willowd_hash + "/FrameworkCaches/CloudKit";

  // Match vg7_live_fixes2.log:112-117: Data parent dir exists with uid=501 0755,
  // while FrameworkCaches/CloudKit does not exist.
  eval.fs[willowd_hash] = FsNode{true, true, false, "", false, false, 501, 20, 0755};

  ProcessSandboxContext homed_ctx;
  homed_ctx.process_name = "homed";
  homed_ctx.signing_id = "com.apple.homed";
  homed_ctx.uid = 501;
  homed_ctx.sandbox_allows_willowd_framework_create = false;

  // Case 1: Reproduce vg8_homed_wifi.log:99 + vg7_step5_health_diag.log:9.
  CacheWriteOutcome blocked =
      eval.SimulateGlobalAccountCacheWrite(homed_ctx, "com.apple.willowd", hash);
  EXPECT_EQ(blocked.cocoa_code, 513);
  EXPECT_EQ(blocked.posix_errno, EPERM);
  EXPECT_TRUE(blocked.sandbox_denied);

  // Case 2: Even if FrameworkCaches/CloudKit dir already exists on Data (0755 uid=501),
  // unpatched Sandbox profile still denies file-write-create for homed.
  eval.fs[fw_ck] = FsNode{true, true, false, "", false, false, 501, 20, 0755};
  CacheWriteOutcome still_sandbox_blocked =
      eval.SimulateGlobalAccountCacheWrite(homed_ctx, "com.apple.willowd", hash);
  EXPECT_EQ(still_sandbox_blocked.cocoa_code, 513);
  EXPECT_EQ(still_sandbox_blocked.posix_errno, EPERM);
  EXPECT_TRUE(still_sandbox_blocked.sandbox_denied);

  // Case 3: Once Sandbox allows com.apple.willowd writes, POSIX DAC uid=0 still fails EPERM,
  // whereas uid=501 succeeds.
  homed_ctx.sandbox_allows_willowd_framework_create = true;
  eval.fs[fw_ck].uid = 0;
  CacheWriteOutcome root_owned =
      eval.SimulateGlobalAccountCacheWrite(homed_ctx, "com.apple.willowd", hash);
  EXPECT_EQ(root_owned.cocoa_code, 513);
  EXPECT_EQ(root_owned.posix_errno, EPERM);
  EXPECT_TRUE(!root_owned.sandbox_denied);

  eval.fs[fw_ck].uid = 501;
  CacheWriteOutcome ok =
      eval.SimulateGlobalAccountCacheWrite(homed_ctx, "com.apple.willowd", hash);
  EXPECT_EQ(ok.cocoa_code, 0);
  EXPECT_EQ(ok.posix_errno, 0);

  // Case 4: Immutable flag on existing Data dir fails EPERM/513.
  eval.fs[fw_ck].immutable = true;
  CacheWriteOutcome imm =
      eval.SimulateGlobalAccountCacheWrite(homed_ctx, "com.apple.willowd", hash);
  EXPECT_EQ(imm.cocoa_code, 513);
  EXPECT_EQ(imm.posix_errno, EPERM);
}

void TestSafeDataRepairGuardrails() {
  CachePolicyEvaluator eval;
  ProcessSandboxContext ctx;
  ctx.uid = 501;
  ctx.sandbox_allows_willowd_framework_create = false;

  const std::string safe_ck =
      "/Users/piano/Library/Caches/CloudKit/com.apple.willowd/99a78ea4d1a875fa234106c419e53ee00755ed24/FrameworkCaches/CloudKit";
  RepairDecision r_ck = eval.EvaluateDataRepair(ctx, "piano", safe_ck);
  EXPECT_TRUE(r_ck.eligible);
  EXPECT_TRUE(r_ck.would_create_dirs);
  EXPECT_TRUE(r_ck.macf_still_blocks_create);

  const std::string safe_hk = "/Users/piano/Library/HomeKit";
  eval.fs[safe_hk] = FsNode{true, true, false, "", false, false, 0, 0, 0755};
  RepairDecision r_hk = eval.EvaluateDataRepair(ctx, "piano", safe_hk);
  EXPECT_TRUE(r_hk.eligible);
  EXPECT_TRUE(!r_hk.would_create_dirs);
  EXPECT_TRUE(r_hk.would_fix_ownership);

  // Sealed / System / Preboot / traversal / foreign paths must all be rejected.
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", "/System/Library/Caches/CloudKit").eligible);
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", "/private/preboot/foo").eligible);
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", "/Library/Caches/com.apple.homed").eligible);
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", "/Users/piano/Library/HomeKit/../../etc").eligible);
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", "Library/HomeKit").eligible);
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", "/Users/other/Library/HomeKit").eligible);

  // Symlink escaping user Data home must be rejected.
  eval.fs["/Users/piano/Library/Caches/CloudKit/com.apple.willowd"] =
      FsNode{true, false, true, "/System/Library/Caches/CloudKit", false, false, 501, 20, 0777};
  EXPECT_TRUE(!eval.EvaluateDataRepair(ctx, "piano", safe_ck).eligible);
}

void TestVolfsUnionTraversal() {
  VolfsResolver volfs;
  volfs.config_volfs_enabled = true;
  volfs.config_union_mounts_enabled = true;

  // Lower sealed APFS System mount (fsid 100) covered by upper bindfs union mount (fsid 200).
  VolfsResolver::MountNode lower_sys;
  lower_sys.volfs_id = 100;
  lower_sys.supports_vol_groups = true;
  lower_sys.has_root_via_vfs_root = true;
  lower_sys.paths_by_ino[2] = "/System/Library/Extensions";
  lower_sys.paths_by_ino[12345] = "/System/Library/Extensions/AppleUSB.kext";

  VolfsResolver::MountNode upper_bindfs;
  upper_bindfs.volfs_id = 200;
  upper_bindfs.mnt_flag = VolfsResolver::kMntUnion;
  upper_bindfs.hide_lower_enabled = true;
  upper_bindfs.virt_lower_volfs_id = 100;
  upper_bindfs.covered_volfs_id = 100;
  upper_bindfs.paths_by_ino[2] = "/System/Library/Extensions";
  upper_bindfs.paths_by_ino[999] = "/System/Library/Extensions/NativeAdrenoMetal.bundle";

  volfs.mounts[100] = lower_sys;
  volfs.mounts[200] = upper_bindfs;

  // 1. Unknown volfs ID preserves EINVAL (not ENOENT).
  auto unk = volfs.ResolveVolfsPath("999/123", 1024);
  EXPECT_EQ(unk.error, EINVAL);

  // 2. Malformed fsid 0 or missing slash returns EINVAL; id > INT_MAX returns ENOENT.
  EXPECT_EQ(volfs.ResolveVolfsPath("0/2", 1024).error, EINVAL);
  EXPECT_EQ(volfs.ResolveVolfsPath("200", 1024).error, EINVAL);
  EXPECT_EQ(volfs.ResolveVolfsPath("2147483648/2", 1024).error, ENOENT);

  // 3. Upper mount inode resolves directly without union traversal.
  auto upper_hit = volfs.ResolveVolfsPath("200/999", 1024);
  EXPECT_EQ(upper_hit.error, 0);
  EXPECT_EQ(upper_hit.realpath, std::string("/System/Library/Extensions/NativeAdrenoMetal.bundle"));
  EXPECT_TRUE(!upper_hit.traversed_union_covered);

  // 4. Bit-56 tagged inode traverses via virt_union_lower_mount().
  const uint64_t tagged = 12345ULL | VolfsResolver::kVirtUnionLowerInoBit;
  const std::string tagged_path = "200/" + std::to_string(tagged);
  auto virt_hit = volfs.ResolveVolfsPath(tagged_path.c_str(), 1024);
  EXPECT_EQ(virt_hit.error, 0);
  EXPECT_EQ(virt_hit.realpath, std::string("/System/Library/Extensions/AppleUSB.kext"));
  EXPECT_TRUE(virt_hit.traversed_virt_lower);

  // 5. Untagged lower inode on MNT_UNION mount fails BEFORE unionget:, succeeds AFTER!
  volfs.config_union_mounts_enabled = false;
  auto no_union = volfs.ResolveVolfsPath("200/12345", 1024);
  EXPECT_EQ(no_union.error, ENOENT);

  volfs.config_union_mounts_enabled = true;
  auto union_hit = volfs.ResolveVolfsPath("200/12345", 1024);
  EXPECT_EQ(union_hit.error, 0);
  EXPECT_EQ(union_hit.realpath, std::string("/System/Library/Extensions/AppleUSB.kext"));
  EXPECT_TRUE(union_hit.traversed_union_covered);

  // 6. Alias `@` resolves ino=2; non-VG uses VFS_ROOT, VG uses VFS_VGET.
  auto alias_upper = volfs.ResolveVolfsPath("200/@", 1024);
  EXPECT_EQ(alias_upper.error, 0);
  EXPECT_TRUE(alias_upper.used_vfs_root);
  auto alias_lower = volfs.ResolveVolfsPath("100/@", 1024);
  EXPECT_EQ(alias_lower.error, 0);
  EXPECT_TRUE(!alias_lower.used_vfs_root);

  // 7. CONFIG_VOLFS disabled matches unpatched piano XNU (ENOENT).
  volfs.config_volfs_enabled = false;
  EXPECT_EQ(volfs.ResolveVolfsPath("200/999", 1024).error, ENOENT);
}

void TestNecpSigningIdIndependentOfAppId() {
  // Exact macOS 27.3 nesessionmanager local-network privacy chain.
  const std::vector<NecpKernelPolicy> chain = {
      NecpKernelPolicy{0x4696,
                       necp_bits::kAllInterfaces | necp_bits::kSigningIdentifier,
                       0, 0, 0, "PathRuleDefaultNonSystemIdentifier",
                       NecpResult::kSkip, 0x46a0},
      NecpKernelPolicy{0x4698,
                       necp_bits::kAllInterfaces | necp_bits::kDelegateIsPlatformBinary,
                       0, 0, 0, "",
                       NecpResult::kSkip, 0x46c8},
      NecpKernelPolicy{0x46a0,
                       necp_bits::kAllInterfaces,
                       0, 0, 0, "",
                       NecpResult::kDropOrPrompt, 0},
      NecpKernelPolicy{0x46c8,
                       necp_bits::kAllInterfaces,
                       0, 0, 0, "",
                       NecpResult::kPass, 0},
  };

  // Platform daemons (no APP_ID on socket condition): homed, rapportd, AirPlayXPCHelper.
  const char* kPlatformIds[] = {
      "com.apple.homed", "com.apple.rapportd", "com.apple.AirPlayXPCHelper",
  };
  for (const char* sid : kPlatformIds) {
    NecpSocketContext sock{0, 0, sid, true, true};

    // Unpatched XNU ignores SIGNING_IDENTIFIER when APP_ID == 0,
    // false-matches 0x4696 and jumps directly to 0x46a0 (DropOrPrompt).
    uint32_t legacy_order = 0;
    NecpResult legacy_res =
        NecpPolicyEngine::EvaluateChain(chain, sock, false, &legacy_order);
    EXPECT_EQ(legacy_res, NecpResult::kDropOrPrompt);
    EXPECT_EQ(legacy_order, 0x46a0U);

    // Patched XNU rejects 0x4696, evaluates 0x4698 (platform binary), and skips to 0x46c8 (Pass).
    uint32_t patched_order = 0;
    NecpResult patched_res =
        NecpPolicyEngine::EvaluateChain(chain, sock, true, &patched_order);
    EXPECT_EQ(patched_res, NecpResult::kPass);
    EXPECT_EQ(patched_order, 0x46c8U);
  }

  // Non-platform process with matching fallback signing identifier still hits 0x46a0.
  NecpSocketContext default_non_sys{0, 0, "PathRuleDefaultNonSystemIdentifier", false, true};
  uint32_t non_sys_order = 0;
  EXPECT_EQ(NecpPolicyEngine::EvaluateChain(chain, default_non_sys, true, &non_sys_order),
            NecpResult::kDropOrPrompt);
  EXPECT_EQ(non_sys_order, 0x46a0U);

  // Negated SIGNING_IDENTIFIER without APP_ID works independently after patch.
  NecpKernelPolicy neg_rule{1, necp_bits::kSigningIdentifier, necp_bits::kSigningIdentifier,
                            0, 0, "com.apple.homed", NecpResult::kPass, 0};
  EXPECT_TRUE(!NecpPolicyEngine::CheckPolicyPatched(neg_rule, NecpSocketContext{0, 0, "com.apple.homed", true, true}));
  EXPECT_TRUE(NecpPolicyEngine::CheckPolicyPatched(neg_rule, NecpSocketContext{0, 0, "com.apple.rapportd", true, true}));

  // Deduplication: two policies with different cond_signing_identifier must NOT collapse.
  NecpKernelPolicy p1{10, necp_bits::kAllInterfaces | necp_bits::kSigningIdentifier,
                      0, 0, 0, "PathRuleDefaultNonSystemIdentifier", NecpResult::kSkip, 0x46a0};
  NecpKernelPolicy p2{11, necp_bits::kAllInterfaces | necp_bits::kSigningIdentifier,
                      0, 0, 0, "com.apple.homed", NecpResult::kSkip, 0x46c8};
  EXPECT_TRUE(NecpPolicyEngine::IsPolicyUnnecessaryLegacy(p2, p1));     // Bug: incorrectly collapses!
  EXPECT_TRUE(!NecpPolicyEngine::IsPolicyUnnecessaryPatched(p2, p1));   // Fixed: distinct!
  EXPECT_TRUE(NecpPolicyEngine::IsPolicyUnnecessaryPatched(p1, p1));    // Same signing ID collapses.
}

void TestTelemetryTriageClassifier() {
  HomeKitTelemetrySnapshot v13_19;
  v13_19.cloudkit_cocoa_error = 513;
  v13_19.cloudkit_posix_errno = EPERM;
  v13_19.sandbox_deny_framework_caches = true;
  v13_19.data_willowd_dir_writable = true;
  v13_19.opendirectory_conn_invalid = true;
  v13_19.homed_future_wait_stalled = true;
  v13_19.cloudd_secitem_error = -26275;
  v13_19.secd_ks_crypt_error = -536870184;
  v13_19.necp_signing_id_patched = false;
  v13_19.config_volfs_enabled = false;
  v13_19.kernel_nullfs_enabled = true;
  v13_19.mount_nullfs_userspace_present = false;

  std::vector<TriageFinding> findings = HomeKitTriageClassifier::Classify(v13_19);
  EXPECT_EQ(findings.size(), 6U);
  for (const auto& f : findings) {
    // None of the kernel/MACF/SEP findings should falsely claim Data mkdir solves them.
    EXPECT_TRUE(!f.fixed_by_data_mkdir);
  }
}

void TestPrecisionMacfHomedSandboxM3Filter() {
  using Filter = PrecisionMacfHomedSandboxFilter;
  Filter f;
  const std::vector<Filter::PolicyStep> sandbox_eperm = {{"Sandbox", EPERM}};
  const std::string hash = "99a78ea4d1a875fa234106c419e53ee00755ed24";
  const std::string willowd_hash =
      "/Users/piano/Library/Caches/CloudKit/com.apple.willowd/" + hash;
  const std::string fw_caches = willowd_hash + "/FrameworkCaches";
  const std::string fw_ck = fw_caches + "/CloudKit";

  // 1. Allow cases: homed creating FrameworkCaches, CloudKit, and cache files.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, willowd_hash, true, "FrameworkCaches", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_ck, true, "account_info_cache.plist", 0, Filter::VType::kVReg},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, fw_ck + "/account_info_cache.plist", true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), 0);

  // 2. Allow all remaining CloudKit cache daemons including MAXCOMLEN=16 truncated findmydevice-us.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"willowd", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"suggestd", 501,
          "/Users/piano/Library/Caches/CloudKit/com.apple.suggestd/8adb242bdb773bf00003328e33b368de53fd11ff/FrameworkCaches",
          true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"donotdisturbd", 501,
          "/Users/piano/Library/Caches/CloudKit/com.apple.donotdisturbd/f07c1a596bba1c350d66de547743ba525e395d90/FrameworkCaches",
          true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"findmydevice-us", 501,
          "/Users/piano/Library/Caches/CloudKit/com.apple.icloud.findmydeviced/955af81f6f432f1a7e8272bff12f0da2084d8482/FrameworkCaches",
          true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"findmydevice-user-agent", 501,
          "/Users/piano/Library/Caches/CloudKit/com.apple.icloud.findmydeviced/955af81f6f432f1a7e8272bff12f0da2084d8482/FrameworkCaches",
          true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);

  // 3. Allow homed PROC_INFO_CALL_LISTPIDS with target == PROC_NULL.
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"homed", 501, Filter::kProcInfoCallListPids, true, 0},
      sandbox_eperm), 0);

  // 4. Deny non-Sandbox policies (e.g. AMFI or Quarantine alongside Sandbox).
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      {{"AMFI", EPERM}}), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      {{"Sandbox", EPERM}, {"AMFI", EPERM}}), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      {{"Sandbox", EACCES}}), EACCES);
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"homed", 501, Filter::kProcInfoCallListPids, true, 0},
      {{"AMFI", EPERM}}), EPERM);

  // 5. Deny UID 0 and system UIDs < 500.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 0, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 499, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 0, fw_ck + "/account_info_cache.plist", true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"homed", 0, Filter::kProcInfoCallListPids, true, 0},
      sandbox_eperm), EPERM);

  // 6. Deny '..', path traversal, /System, /Library, /private, /var, and non-Users /System/Volumes/Data prefixes.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/Users/piano/../Library/Caches/CloudKit/com.apple.willowd/" + hash + "/FrameworkCaches",
                             true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_ck, true, "..", Filter::kIsDotDot, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_ck, true, "../escape", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/System/Library/Caches/CloudKit/com.apple.willowd/" + hash + "/FrameworkCaches",
                             true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/Library/Caches/CloudKit/com.apple.willowd/" + hash + "/FrameworkCaches",
                             true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/private/var/Caches/CloudKit/com.apple.willowd/" + hash + "/FrameworkCaches",
                             true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/var/Caches/CloudKit/com.apple.willowd/" + hash + "/FrameworkCaches",
                             true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);

  // 7. Deny unlisted processes, cross-daemon containers, arbitrary targets, symlinks, non-O_CREAT open, overflow.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"curl", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"findmydevice-user-evil", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501,
          "/Users/piano/Library/Caches/CloudKit/com.apple.suggestd/" + hash + "/FrameworkCaches",
          true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, willowd_hash, true, "arbitrary.plist", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_caches, true, "arbitrary_dir", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_ck, true, "escape_symlink", 0, Filter::VType::kVLnk},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, fw_ck + "/account_info_cache.plist", true, Filter::kFWrite},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, fw_ck + "/account_info_cache.plist", false, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501,
          fw_ck + "/" + std::string(200, 'a') + "/" + std::string(200, 'b'),
          true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);

  // 8. Deny proc_info when target != NULL, wrong callnum, or wrong process.
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"homed", 501, Filter::kProcInfoCallListPids, false, 0},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"homed", 501, Filter::kProcInfoCallPidInfo, true, 0},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"curl", 501, Filter::kProcInfoCallListPids, true, 0},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"suggestd", 501, Filter::kProcInfoCallListPids, true, 0},
      sandbox_eperm), EPERM);

  // 9. Runtime sysctl toggle security.mac.piano_ck_sandbox_allow = 0 disables all overrides.
  f.sysctl_piano_ck_sandbox_allow = 0;
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, fw_ck + "/account_info_cache.plist", true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalProcInfo(
      Filter::ProcInfoReq{"homed", 501, Filter::kProcInfoCallListPids, true, 0},
      sandbox_eperm), EPERM);
}

void TestPrecisionMacfR6FirmlinkAndLongPaths() {
  using Filter = PrecisionMacfHomedSandboxFilter;
  Filter f;
  const std::vector<Filter::PolicyStep> sandbox_eperm = {{"Sandbox", EPERM}};
  const std::string hash = "99a78ea4d1a875fa234106c419e53ee00755ed24";
  const std::string acct_hash64 =
      "09da6756bb099d2ba4d233a80a183601f7e887565f67ba8935811972a7c8518b";

  // Firmlinked (/System/Volumes/Data/Users/...) and non-firmlinked (/Users/...) paths.
  const std::string data_prefix = "/System/Volumes/Data";
  const std::string rel_willowd_hash =
      "/Users/piano/Library/Caches/CloudKit/com.apple.willowd/" + hash;
  const std::string rel_fw_caches = rel_willowd_hash + "/FrameworkCaches";
  const std::string rel_fw_ck = rel_fw_caches + "/CloudKit";
  const std::string rel_acct_cache = rel_fw_ck + "/CloudKitAccountInfoCache";
  const std::string rel_acct_dir = rel_acct_cache + "/" + acct_hash64;  // 210 B
  const std::string rel_acct_file = rel_acct_dir + "/AccountInfoCache.archive";  // 235 B

  const std::string data_willowd_hash = data_prefix + rel_willowd_hash;
  const std::string data_fw_caches = data_prefix + rel_fw_caches;
  const std::string data_fw_ck = data_prefix + rel_fw_ck;
  const std::string data_acct_cache = data_prefix + rel_acct_cache;
  const std::string data_acct_dir = data_prefix + rel_acct_dir;    // 230 B (+NUL=231)
  const std::string data_acct_file = data_prefix + rel_acct_file;  // 255 B (+NUL=256)
  // > 256 B atomic-write temp file & longer daemon dir (strictly fails pathbuf[256], passes 512).
  const std::string data_acct_atomic_tmp =
      data_acct_dir + "/AccountInfoCache.archive.sb-12345678-abcdef";  // 274 B (+NUL=275)
  const std::string data_fmd_file =
      data_prefix + "/Users/piano/Library/Caches/CloudKit/com.apple.icloud.findmydeviced/"
      "955af81f6f432f1a7e8272bff12f0da2084d8482/FrameworkCaches/CloudKit/"
      "CloudKitAccountInfoCache/" + acct_hash64 + "/AccountInfoCache.archive";  // 268 B (+NUL=269)

  // Verify exact byte-length preconditions for the long-path tests.
  EXPECT_EQ(Filter::kStackPathBufSize, 512U);
  EXPECT_EQ(data_acct_dir.size(), 230U);
  EXPECT_EQ(data_acct_file.size(), 255U);
  EXPECT_TRUE(data_acct_atomic_tmp.size() > 256U && data_acct_atomic_tmp.size() <= 511U);
  EXPECT_TRUE(data_fmd_file.size() > 256U && data_fmd_file.size() <= 511U);

  // 1. Positive: Firmlinked (/System/Volumes/Data/Users/...) full create + open lifecycle.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_willowd_hash, true, "FrameworkCaches", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_fw_caches, true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_fw_ck, true, "CloudKitAccountInfoCache", 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_acct_cache, true, acct_hash64, 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_acct_dir, true, "AccountInfoCache.archive.sb-12345678-abcdef", 0, Filter::VType::kVReg},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, data_acct_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, data_acct_atomic_tmp, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"findmydevice-us", 501, data_fmd_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), 0);

  // 2. Positive: Non-firmlinked (/Users/...) parity on the same 64-hex CloudKitAccountInfoCache path.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, rel_acct_cache, true, acct_hash64, 0, Filter::VType::kVDir},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, rel_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, rel_acct_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), 0);

  // 3. Negative: Sensitive user paths under /System/Volumes/Data/Users/... (Keychains).
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/System/Volumes/Data/Users/piano/Library/Keychains",
                             true, "login.keychain-db", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, "/System/Volumes/Data/Users/piano/Library/Keychains/login.keychain-db",
                           true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);

  // 4. Negative: '..' path traversal under /System/Volumes/Data/Users/...
  const std::string traversal_dir =
      "/System/Volumes/Data/Users/piano/Library/Caches/CloudKit/com.apple.willowd/../../Keychains";
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, traversal_dir, true, "login.keychain-db", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, traversal_dir + "/login.keychain-db",
                           true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_acct_dir, true, "..", Filter::kIsDotDot, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_acct_dir, true, "../escape", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);

  // 5. Negative: Non-Users paths under /System/Volumes/Data (e.g. /etc/passwd, double prefix, wrong volume).
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/System/Volumes/Data/etc", true, "passwd", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, "/System/Volumes/Data/etc/passwd", true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, data_prefix + data_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/System/Volumes/DataUsers/piano/Library/Caches/CloudKit/com.apple.willowd/" + hash + "/FrameworkCaches",
                             true, "CloudKit", 0, Filter::VType::kVDir},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, "/System/Volumes/Preboot" + rel_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);

  // 6. Boundary + Negative: Exact 511 B allowed vs truncated > 511 B (512 B, +NUL=513) refused.
  // Every component <= 255 B so refusal is strictly enforced by kStackPathBufSize == 512.
  const std::string dir_511 = data_acct_dir + "/" + std::string(140, 'a') + "/" + std::string(139, 'b');  // 230+1+140+1+139 = 511
  const std::string dir_512 = data_acct_dir + "/" + std::string(140, 'a') + "/" + std::string(140, 'b');  // 512 (> 511)
  EXPECT_EQ(dir_511.size(), 511U);
  EXPECT_EQ(dir_512.size(), 512U);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, dir_511, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 501, dir_512, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);

  const std::string open_511 = data_acct_dir + "/" + std::string(128, 'a') + "/" + std::string(126, 'b') + "/AccountInfoCache.archive";  // 511
  const std::string open_512 = data_acct_dir + "/" + std::string(128, 'a') + "/" + std::string(127, 'b') + "/AccountInfoCache.archive";  // 512
  EXPECT_EQ(open_511.size(), 511U);
  EXPECT_EQ(open_512.size(), 512U);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, open_511, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), 0);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 501, open_512, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);

  // 7. Negative: Wrong process (Safari / curl) on firmlinked CloudKitAccountInfoCache path.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"Safari", 501, data_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"Safari", 501, data_acct_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"curl", 501, data_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"curl", 501, data_acct_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);

  // 8. Negative: Root UID 0 and system UID < 500 (499) on firmlinked CloudKitAccountInfoCache path.
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 0, data_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeCreate(
      Filter::VnodeCreateReq{"homed", 499, data_acct_dir, true, "AccountInfoCache.archive", 0, Filter::VType::kVReg},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 0, data_acct_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
  EXPECT_EQ(f.EvalVnodeOpen(
      Filter::VnodeOpenReq{"homed", 499, data_acct_file, true, Filter::kFWrite | Filter::kOCreat},
      sandbox_eperm), EPERM);
}

}  // namespace

int main() {
  TestHomedCloudKitSandboxDenialAndDacContrast();
  TestSafeDataRepairGuardrails();
  TestVolfsUnionTraversal();
  TestNecpSigningIdIndependentOfAppId();
  TestTelemetryTriageClassifier();
  TestPrecisionMacfHomedSandboxM3Filter();
  TestPrecisionMacfR6FirmlinkAndLongPaths();

  if (g_failures != 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s)\n", g_failures);
    return 1;
  }
  std::printf("PASS: homekit_cache_policy_host (7/7 suites, 0 failures)\n");
  return 0;
}
