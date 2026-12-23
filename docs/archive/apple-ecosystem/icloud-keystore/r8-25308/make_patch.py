#!/usr/bin/env python3
# Applies the -25308 login-unlock seed edit to a COPY of KeyStoreStandIn.cpp (r7 sha e6229691...).
# usage: make_patch.py <in> <out>
import sys
src = open(sys.argv[1]).read()
def rep(old, new, count=1):
    global src
    n = src.count(old)
    assert n == count, (n, old[:80])
    src = src.replace(old, new)

rep("""    Staging fStaging{false, false, 0};

    Node *findLocked(uint32_t uid) const
""", """    Staging fStaging{false, false, 0};
    // r8 -25308: per-boot login-unlock seed. Recorded ONLY when the staged bag (createBag/SetSystem
    // or UnlockBag) is actually unlocked for a uid >= kMinUserUid; cleared by LockBag/UnloadBag of
    // that uid. Never global: other uids and system bag are unaffected.
    uint32_t fLoginUid = 0;
    bool fLoginUnlocked = false;

    bool seedFor(uint32_t uid) const { return fLoginUnlocked && uid >= kMinUserUid && fLoginUid == uid; }

    void noteLoginLocked(uint32_t uid, bool unlocked)
    {
        if (uid < kMinUserUid)
            return;
        if (unlocked) {
            fLoginUid = uid;
            fLoginUnlocked = true;
        } else if (fLoginUid == uid) {
            fLoginUnlocked = false;
        }
    }

    Node *findLocked(uint32_t uid) const
""")
rep("""        n->unlocked = defaultUnlocked;
        n->next = fHead;""", """        n->unlocked = defaultUnlocked || seedFor(uid);
        n->next = fHead;""")
rep("""                n->registered = true;
                n->unlocked = fStaging.unlocked;
                fStaging.uid = uid;""", """                n->registered = true;
                n->unlocked = fStaging.unlocked || seedFor(uid);
                if (fStaging.unlocked)
                    noteLoginLocked(uid, true);
                fStaging.uid = uid;""")
rep("""                if (Node *n = findLocked(static_cast<uint32_t>(neg)); n && n->registered) {
                    n->registered = false;
                    n->unlocked = false;
                    ok = true;""", """                if (Node *n = findLocked(static_cast<uint32_t>(neg)); n && n->registered) {
                    n->registered = false;
                    n->unlocked = false;
                    noteLoginLocked(n->uid, false);
                    ok = true;""")
rep("""                if (fStaging.uid >= kMinUserUid) {
                    if (Node *n = ensureLocked(fStaging.uid, unlocked))
                        n->unlocked = unlocked;
                }""", """                if (fStaging.uid >= kMinUserUid) {
                    if (Node *n = ensureLocked(fStaging.uid, unlocked))
                        n->unlocked = unlocked;
                    noteLoginLocked(fStaging.uid, unlocked);
                }""")
rep("""                } else {
                    n->unlocked = unlocked;
                    rc = kIOReturnSuccess;
                }""", """                } else {
                    n->unlocked = unlocked;
                    noteLoginLocked(static_cast<uint32_t>(neg), unlocked);
                    rc = kIOReturnSuccess;
                }""")
rep("""        fHead = nullptr;
        fStaging = Staging{false, false, 0};""", """        fHead = nullptr;
        fStaging = Staging{false, false, 0};
        fLoginUid = 0;
        fLoginUnlocked = false;""")
open(sys.argv[2], "w").write(src)
