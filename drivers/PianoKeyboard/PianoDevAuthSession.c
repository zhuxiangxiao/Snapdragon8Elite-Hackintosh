/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The devauth session (PianoDevAuthSession.h): the call sequence into QTEE and the local objects QTEE calls back. Arguments of a
 * callback come checked against the outbound buffer by qtee_invoke; here each op also checks their shape before it touches them. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "PianoDevAuthSession.h"

enum {StepClientEnv = 1, StepListenerService, StepRegister, StepLoader, StepLoad, StepToken};
enum {RootClientEnv = 5, ClientOpen = 0, RegisterListener = 0, LoaderLoadFromBuffer = 1, AppSendRequest = 0};
enum {PrimordialMapRegion = 0, PrimordialYield = 1, PrimordialSleep = 2};
enum {ListenerRequest = 0, ListenerWait = 1};
#define MAPPING_INFO 20u   /* {u64 pa, u64 len, u32 perms}, packed */
#define PERM_RW 6u         /* QTEE's read 4 | write 2 */
#define REQ_LEN 4160u      /* 4096-byte payload + 64-byte header */
#define PAYLOAD_LEN 4096u
#define DIST_NAME 256u
#define TOKEN_END 24u      /* response_out holds status at [0..3], word1 at [4..7], payload at [8..23] */
#define PAGE_MASK 0xfffu

static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void put_le(uint8_t *p, uint64_t v, unsigned n) {for (unsigned i = 0; i < n; ++i) p[i] = (uint8_t)(v >> (8 * i));}

/* The loader's and AppSendRequest's buffers: file scope, the kernel thread's stack is small. */
static uint8_t request[REQ_LEN], rsp_in[REQ_LEN], request_out[REQ_LEN], response_out[REQ_LEN], dist_name[DIST_NAME];
static const uint8_t app_name[8] = "devauth";

static void encode_hex_lower(const uint8_t *src, unsigned n, uint8_t *dst)
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < n; ++i) {
        dst[2u * i] = (uint8_t)hex[src[i] >> 4];
        dst[2u * i + 1u] = (uint8_t)hex[src[i] & 0xfu];
    }
}

static int valid_fs_mem(const struct piano_devauth *d)
{
    return d->fs_buf != NULL && d->fs_size >= PIANO_FS_BUF_LEN && ((d->fs_pa | d->fs_size) & PAGE_MASK) == 0u;
}

static int is_fs_memory(const struct piano_devauth *d, uint32_t id)
{
    if (!valid_fs_mem(d)) return 0;
    return id == PIANO_DEVAUTH_FS_MEM || (id >= PIANO_DEVAUTH_FS_MAP && id < d->next_fs_map);
}

static int is_listener_memory(const struct piano_devauth *d, uint32_t id)
{
    if (is_fs_memory(d, id)) return 1;
    return id == PIANO_DEVAUTH_RPMB_MEM || id == PIANO_DEVAUTH_PROBE_MEM || (id >= PIANO_DEVAUTH_RPMB_MAP && id < d->next_map);
}

static int32_t primordial(struct piano_devauth *d, struct qtee_callback *cb)
{
    struct qtee_arg *a = cb->args;
    switch (cb->op) {
    case PrimordialMapRegion: {
        if (cb->n != 3 || a[0].type != QteeOB || a[0].size < MAPPING_INFO || a[1].type != QteeIO ||
            !is_listener_memory(d, a[1].object) || a[2].type != QteeOO) return -22;
        uint8_t *info = (uint8_t *)a[0].buf;
        if (is_fs_memory(d, a[1].object)) {
            if (d->next_fs_map >= PIANO_DEVAUTH_FS_MAP_END) {++d->map_refusals; return -28;}
            put_le(info, d->fs_pa, 8);
            put_le(info + 8, d->fs_size, 8);
            put_le(info + 16, PERM_RW, 4);
            a[0].size = MAPPING_INFO;
            a[2].object = d->next_fs_map++;
        } else {
            if (d->next_map >= PIANO_DEVAUTH_MAP_END) {++d->map_refusals; return -28;}
            put_le(info, d->rpmb_pa, 8);
            put_le(info + 8, d->rpmb_size, 8);
            put_le(info + 16, PERM_RW, 4);
            a[0].size = MAPPING_INFO;
            a[2].object = d->next_map++;
        }
        return 0;
    }
    case PrimordialYield:
        if (d->sleep_ms) d->sleep_ms(d, 1);
        return 0;
    case PrimordialSleep:
        if (cb->n != 1 || a[0].type != QteeIB || a[0].size < 4) return -22;
        if (d->sleep_ms) d->sleep_ms(d, le32((const uint8_t *)a[0].buf));
        return 0;
    default:
        return -22;
    }
}

static int32_t listener_dispatch_buf(struct qtee_callback *cb, int (*fn)(void *ctx, uint8_t *buf, uint32_t len),
                                     void *ctx, uint8_t *buf, uint32_t len)
{
    struct qtee_arg *a = cb->args;
    if (cb->op == ListenerWait) return 0;
    if (cb->op != ListenerRequest || cb->n != 6 || a[0].type != QteeOB || a[1].type != QteeOB || a[1].size < 4) return -22;
    for (unsigned i = 2; i < 6; ++i)
        if (a[i].type != QteeOO) return -22;
    if (fn(ctx, buf, len) != 0) return -22;
    a[0].size = 0;
    put_le((uint8_t *)a[1].buf, 0, 4);
    a[1].size = 4;
    for (unsigned i = 2; i < 6; ++i) a[i].object = QTEE_OBJ_NULL;
    return 0;
}

static int rpmb_bridge(void *ctx, uint8_t *buf, uint32_t len)
{
    struct piano_devauth *d = (struct piano_devauth *)ctx;
    return piano_rpmb_dispatch(&d->storage, buf, len, &d->rpmb_stats);
}

static int fs_bridge(void *ctx, uint8_t *buf, uint32_t len)
{
    struct piano_devauth *d = (struct piano_devauth *)ctx;
    if (!valid_fs_mem(d)) return -1;
    return piano_qtee_fs_dispatch(&d->fs, buf, len);
}

static int32_t devauth_dispatch(void *ctx, struct qtee_callback *cb)
{
    struct piano_devauth *d = (struct piano_devauth *)ctx;
    switch (cb->cxt) {
    case PIANO_DEVAUTH_PRIMORDIAL: return primordial(d, cb);
    case PIANO_DEVAUTH_RPMB_CBO: return listener_dispatch_buf(cb, rpmb_bridge, d, d->rpmb, d->rpmb_size);
    case PIANO_DEVAUTH_FS_CBO: return listener_dispatch_buf(cb, fs_bridge, d, d->fs_buf, d->fs_size);
    case PIANO_DEVAUTH_PROBE_CBO: return cb->op == ListenerWait ? 0 : -22;
    default: return -22;
    }
}

void piano_devauth_init(struct piano_devauth *d)
{
    if (!d) return;
    d->qtee.ctx = d, d->qtee.dispatch = devauth_dispatch;
    d->client_env = d->register_obj = d->loader = d->app = QTEE_OBJ_NULL;
    d->stage = DevauthNone, d->failed_step = 0, d->last_result = 0, d->last_scm = 0;
    memset(&d->rpmb_stats, 0, sizeof d->rpmb_stats);
    d->tokens = d->token_failures = 0;
    d->last_cmd = 0, d->last_ta_status = d->last_ta_word1 = d->last_rsp_size = d->empty_tokens = 0;
    d->last_verify_status = 0, d->last_check_status = 0;
    d->last_tok_nz = d->last_tail_nz = 0;
    d->next_map = PIANO_DEVAUTH_RPMB_MAP, d->next_fs_map = PIANO_DEVAUTH_FS_MAP, d->map_refusals = 0;
    d->probe_tried = 0, d->probe_result = 0, d->probe_scm = 0, d->listener_preexisting = 0;
    d->fs_registered = 0, d->fs_preexisting = 0, d->fs_reg_result = 0;
    d->keyver_status = 0, memset(d->keyver, 0, sizeof d->keyver), d->offline_key_present = 0;
}

static int fail(struct piano_devauth *d, uint8_t step, int32_t result, int scm, int fatal)
{
    d->failed_step = step, d->last_result = result, d->last_scm = scm;
    if (fatal) d->stage = DevauthFailed;
    return -5;
}

static int step(struct piano_devauth *d, uint8_t which, uint32_t cxt, uint32_t op, struct qtee_arg *a, unsigned n, uint32_t *out)
{
    int32_t result = 0;
    int err = qtee_invoke(&d->qtee, cxt, op, a, n, &result);
    if (err || result) return fail(d, which, result, err, 1);
    if (out && a[n - 1].object == QTEE_OBJ_NULL) return fail(d, which, 0, 0, 1);
    if (out) *out = a[n - 1].object;
    return 0;
}

static int open_service(struct piano_devauth *d, uint8_t which, uint32_t id, uint32_t *out)
{
    uint8_t v[4];
    put_le(v, id, 4);
    struct qtee_arg a[2] = {{QteeIB, v, 4, 0}, {QteeOO, NULL, 0, 0}};
    return step(d, which, d->client_env, ClientOpen, a, 2, out);
}

static void probe_registration(struct piano_devauth *d)
{
    uint8_t id[4];
    int32_t result = 0;
    if (d->last_scm || !d->last_result) return;
    put_le(id, PIANO_DEVAUTH_PROBE_LISTENER, 4);
    struct qtee_arg reg[3] = {{QteeIB, id, 4, 0}, {QteeIO, NULL, 0, PIANO_DEVAUTH_PROBE_CBO},
                              {QteeIO, NULL, 0, PIANO_DEVAUTH_PROBE_MEM}};
    d->probe_scm = qtee_invoke(&d->qtee, d->register_obj, RegisterListener, reg, 3, &result);
    d->probe_result = d->probe_scm ? 0 : result;
    d->probe_tried = 1;
}

static int register_rpmb_listener(struct piano_devauth *d)
{
    uint8_t id[4];
    put_le(id, PIANO_RPMB_LISTENER, 4);
    struct qtee_arg reg[3] = {{QteeIB, id, 4, 0}, {QteeIO, NULL, 0, PIANO_DEVAUTH_RPMB_CBO}, {QteeIO, NULL, 0, PIANO_DEVAUTH_RPMB_MEM}};
    return step(d, StepRegister, d->register_obj, RegisterListener, reg, 3, NULL);
}

int piano_devauth_open(struct piano_devauth *d)
{
    if (!d || d->qtee.dispatch != devauth_dispatch || d->qtee.ctx != d || d->stage != DevauthNone || !d->rpmb ||
        d->rpmb_size < PIANO_RPMB_BUF_LEN || ((d->rpmb_pa | d->rpmb_size) & PAGE_MASK)) return -22;
    struct qtee_arg env[2] = {{QteeIO, NULL, 0, QTEE_OBJ_NULL}, {QteeOO, NULL, 0, 0}};
    if (step(d, StepClientEnv, QTEE_OBJ_ROOT, RootClientEnv, env, 2, &d->client_env)) return -5;
    d->stage = DevauthClientEnv;
    if (open_service(d, StepListenerService, PIANO_DEVAUTH_CLIENT_REGISTER_LISTENER, &d->register_obj)) return -5;
    if (register_rpmb_listener(d)) {
        probe_registration(d);
        return -5;
    }
    d->stage = DevauthListener;
    return 0;
}

int piano_devauth_retry_register(struct piano_devauth *d)
{
    if (!d || d->qtee.dispatch != devauth_dispatch || d->qtee.ctx != d || d->stage != DevauthFailed ||
        d->failed_step != StepRegister || d->register_obj == QTEE_OBJ_NULL)
        return -22;
    d->stage = DevauthClientEnv;
    d->failed_step = 0, d->last_result = 0, d->last_scm = 0;
    if (register_rpmb_listener(d)) return -5;
    d->stage = DevauthListener;
    return 0;
}

int piano_devauth_bypass_listener(struct piano_devauth *d)
{
    if (!d || d->qtee.dispatch != devauth_dispatch || d->qtee.ctx != d || d->stage != DevauthFailed ||
        d->failed_step != StepRegister || d->last_result != QTEE_ERR_BUSY ||
        !d->probe_tried || d->probe_result != 0 || d->client_env == QTEE_OBJ_NULL)
        return -22;
    d->failed_step = 0, d->last_result = 0, d->last_scm = 0;
    d->listener_preexisting = 1;
    d->stage = DevauthListener;
    return 0;
}

int piano_devauth_register_fs(struct piano_devauth *d)
{
    if (!d || d->qtee.dispatch != devauth_dispatch || d->qtee.ctx != d ||
        d->stage != DevauthListener || d->register_obj == QTEE_OBJ_NULL || !valid_fs_mem(d))
        return -22;
    uint8_t id[4];
    int32_t result = 0;
    put_le(id, PIANO_FS_LISTENER, 4);
    struct qtee_arg reg[3] = {{QteeIB, id, 4, 0}, {QteeIO, NULL, 0, PIANO_DEVAUTH_FS_CBO}, {QteeIO, NULL, 0, PIANO_DEVAUTH_FS_MEM}};
    int err = qtee_invoke(&d->qtee, d->register_obj, RegisterListener, reg, 3, &result);
    if (err || result) {
        d->fs_reg_result = err ? (int32_t)err : result;
        return -5;
    }
    d->fs_reg_result = 0;
    d->fs_registered = 1;
    return 0;
}

int piano_devauth_load(struct piano_devauth *d, const uint8_t *elf, uint32_t size)
{
    int32_t result = 0;
    int err;
    if (!d || d->stage != DevauthListener || !elf || !size) return -22;
    if (d->loader == QTEE_OBJ_NULL && open_service(d, StepLoader, PIANO_DEVAUTH_CLIENT_APP_LOADER, &d->loader)) return -5;
    memset(dist_name, 0, sizeof dist_name);
    struct qtee_arg a[4] = {{QteeIB, (void *)(uintptr_t)elf, size, 0}, {QteeIB, (void *)(uintptr_t)app_name, sizeof app_name, 0},
                            {QteeOB, dist_name, sizeof dist_name, 0}, {QteeOO, NULL, 0, 0}};
    err = qtee_invoke(&d->qtee, d->loader, LoaderLoadFromBuffer, a, 4, &result);
    if (err || result || a[3].object == QTEE_OBJ_NULL) return fail(d, StepLoad, result, err, err != 0);
    d->app = a[3].object;
    d->stage = DevauthLoaded;
    return 0;
}

void piano_devauth_request(const uint8_t uid[16], const uint8_t challenge[16], uint8_t req[128])
{
    if (!uid || !challenge || !req) return;
    memset(req, 0, 128u);
    put_le(req, 1, 4);
    put_le(req + 4, PIANO_DEVAUTH_OFFLINE_TOKEN, 4);
    put_le(req + 8, PAYLOAD_LEN, 4);
    encode_hex_lower(uid, 16u, req + 12);
    memcpy(req + 44, "00000002", 8);   /* key meta */
    memcpy(req + 52, challenge, 16);
}

static void wipe_bytes(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}

static void wipe_cmd_buffers(struct piano_devauth *d)
{
    wipe_bytes(request, sizeof request);
    wipe_bytes(rsp_in, sizeof rsp_in);
    wipe_bytes(request_out, sizeof request_out);
    wipe_bytes(response_out, sizeof response_out);
    if (d->qtee.in) wipe_bytes(d->qtee.in, d->qtee.in_size);
}

static int send_ta_cmd(struct piano_devauth *d, uint32_t cmd, int *err_out, int32_t *res_out, uint32_t *status_out,
                       uint32_t *word1_out, uint32_t *rsp_size_out)
{
    int32_t result = 0;
    uint8_t is64[4];
    memset(rsp_in, 0, sizeof rsp_in);
    memset(request_out, 0, sizeof request_out);
    memset(response_out, 0, sizeof response_out);
    put_le(rsp_in + 4, PAYLOAD_LEN, 4);
    put_le(is64, 1, 4);
    struct qtee_arg a[10] = {
        {QteeIB, request, REQ_LEN, 0}, {QteeIB, rsp_in, REQ_LEN, 0},
        {QteeIB, NULL, 0, 0}, {QteeIB, is64, 4, 0},
        {QteeOB, request_out, REQ_LEN, 0}, {QteeOB, response_out, REQ_LEN, 0},
        {QteeIO, NULL, 0, QTEE_OBJ_NULL}, {QteeIO, NULL, 0, QTEE_OBJ_NULL},
        {QteeIO, NULL, 0, QTEE_OBJ_NULL}, {QteeIO, NULL, 0, QTEE_OBJ_NULL},
    };
    int err = qtee_invoke(&d->qtee, d->app, AppSendRequest, a, 10, &result);
    uint32_t rsp_sz = (!err && !result) ? a[5].size : 0u;
    d->last_cmd = cmd;
    d->last_rsp_size = rsp_sz;
    d->last_ta_status = 0;
    d->last_ta_word1 = 0;
    d->last_tok_nz = 0;
    d->last_tail_nz = 0;
    if (err_out) *err_out = err;
    if (res_out) *res_out = result;
    if (rsp_size_out) *rsp_size_out = rsp_sz;
    if (err || result || rsp_sz < 8u) {
        if (status_out) *status_out = 0;
        if (word1_out) *word1_out = 0;
        return -5;
    }
    uint32_t st = le32(response_out);
    uint32_t w1 = le32(response_out + 4);
    d->last_ta_status = st;
    d->last_ta_word1 = w1;
    if (status_out) *status_out = st;
    if (word1_out) *word1_out = w1;
    return 0;
}

static uint8_t count_nonzero(const uint8_t *p, uint32_t n)
{
    uint8_t nz = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (p[i] != 0) ++nz;
    return nz;
}

int piano_devauth_probe_key_version(struct piano_devauth *d)
{
    if (!d || d->stage != DevauthLoaded) return -22;
    memset(request, 0, sizeof request);
    put_le(request, 1, 4);
    put_le(request + 4, PIANO_DEVAUTH_CMD_KEY_VERSION, 4);
    put_le(request + 8, PAYLOAD_LEN, 4);
    int err = 0;
    int32_t res = 0;
    uint32_t st = 0, w1 = 0, rsz = 0;
    int rc = send_ta_cmd(d, PIANO_DEVAUTH_CMD_KEY_VERSION, &err, &res, &st, &w1, &rsz);
    d->keyver_status = (rc == 0) ? st : (uint32_t)(res ? res : err);
    memset(d->keyver, 0, sizeof d->keyver);
    d->offline_key_present = 0;
    if (rc == 0 && st == 0u && w1 == 8u && rsz >= 16u) {
        memcpy(d->keyver, response_out + 8, 8);
        d->keyver[8] = '\0';
        d->offline_key_present = 1;
    }
    wipe_cmd_buffers(d);
    if (rc != 0 || st != 0u) {
        fail(d, StepToken, res ? res : (int32_t)st, err, err != 0);
        return -5;
    }
    return 0;
}

int piano_devauth_prepare_online(struct piano_devauth *d, const uint8_t uid[16], uint8_t host_challenge[16])
{
    if (!d || d->stage != DevauthLoaded || !uid || !host_challenge) return -22;
    memset(host_challenge, 0, 16);

    int err = 0;
    int32_t res = 0;
    uint32_t st = 0, w1 = 0, rsz = 0;

    /* 1) 0x2000 BlackUid check: 0xaa00000c (not listed) or 0xaa000018 (empty list) permit; 0 means blacklisted. */
    memset(request, 0, sizeof request);
    put_le(request, 1, 4);
    put_le(request + 4, PIANO_DEVAUTH_CMD_BLACK_UID_CHECK, 4);
    put_le(request + 8, PAYLOAD_LEN, 4);
    encode_hex_lower(uid, 16u, request + 12);
    memcpy(request + 44, "40000002", 8);
    if (send_ta_cmd(d, PIANO_DEVAUTH_CMD_BLACK_UID_CHECK, &err, &res, &st, &w1, &rsz) != 0 ||
        (st != PIANO_DEVAUTH_ERR_NOT_FOUND && st != PIANO_DEVAUTH_ERR_EMPTY)) {
        wipe_cmd_buffers(d);
        ++d->token_failures;
        return fail(d, StepToken, res ? res : (int32_t)st, err, err != 0);
    }

    /* 2) 0x2007 OnlineKey check: verifies UID exists in the 40000002 keychain loaded via FILE_SERVICE. */
    memset(request, 0, sizeof request);
    put_le(request, 1, 4);
    put_le(request + 4, PIANO_DEVAUTH_CMD_ONLINE_KEY_CHECK, 4);
    put_le(request + 8, PAYLOAD_LEN, 4);
    encode_hex_lower(uid, 16u, request + 12);
    memcpy(request + 44, "40000002", 8);
    int check_rc = send_ta_cmd(d, PIANO_DEVAUTH_CMD_ONLINE_KEY_CHECK, &err, &res, &st, &w1, &rsz);
    d->last_check_status = (check_rc == 0) ? st : (uint32_t)(res ? res : err);
    if (check_rc != 0 || st != 0u) {
        wipe_cmd_buffers(d);
        ++d->token_failures;
        return fail(d, StepToken, res ? res : (int32_t)st, err, err != 0);
    }

    /* 3) 0x2008 Challenge get: request 16-byte hardware RNG host challenge. */
    memset(request, 0, sizeof request);
    put_le(request, 1, 4);
    put_le(request + 4, PIANO_DEVAUTH_CMD_CHALLENGE_GET, 4);
    put_le(request + 8, PAYLOAD_LEN, 4);
    put_le(request + 12, 16, 4);
    int chal_rc = send_ta_cmd(d, PIANO_DEVAUTH_CMD_CHALLENGE_GET, &err, &res, &st, &w1, &rsz);
    uint8_t nz = (chal_rc == 0 && rsz >= TOKEN_END) ? count_nonzero(response_out + 8, 16u) : 0u;
    d->last_tok_nz = nz;
    if (chal_rc == 0 && st == 0u && w1 == 16u && rsz >= TOKEN_END && nz > 0u) {
        memcpy(host_challenge, response_out + 8, 16);
        wipe_cmd_buffers(d);
        return 0;
    }
    wipe_cmd_buffers(d);
    ++d->token_failures;
    return fail(d, StepToken, res ? res : (int32_t)(st ? st : -6), err, err != 0);
}

int piano_devauth_online_token(struct piano_devauth *d, const uint8_t uid[16], const uint8_t host_challenge[16],
                               const uint8_t kbd_token[16], const uint8_t kbd_challenge[16], uint8_t host_token[16])
{
    if (!d || d->stage != DevauthLoaded || !uid || !host_challenge || !kbd_token || !kbd_challenge || !host_token) return -22;
    memset(host_token, 0, 16);

    int err = 0;
    int32_t res = 0;
    uint32_t st = 0, w1 = 0, rsz = 0;

    /* 1) 0x200a Verify keyboard proof against host_challenge using 40000002 online key. */
    memset(request, 0, sizeof request);
    put_le(request, 1, 4);
    put_le(request + 4, PIANO_DEVAUTH_CMD_ONLINE_VERIFY, 4);
    put_le(request + 8, PAYLOAD_LEN, 4);
    encode_hex_lower(uid, 16u, request + 12);
    memcpy(request + 44, "40000002", 8);
    memcpy(request + 52, host_challenge, 16);
    encode_hex_lower(kbd_token, 16u, request + 68);
    int vfy_rc = send_ta_cmd(d, PIANO_DEVAUTH_CMD_ONLINE_VERIFY, &err, &res, &st, &w1, &rsz);
    d->last_verify_status = (vfy_rc == 0) ? st : (uint32_t)(res ? res : err);
    if (vfy_rc != 0 || st != 0u) {
        wipe_cmd_buffers(d);
        ++d->token_failures;
        return fail(d, StepToken, res ? res : (int32_t)st, err, err != 0);
    }

    /* 2) 0x2010 Derive 16-byte host token for kbd_challenge using 40000002 online key. */
    memset(request, 0, sizeof request);
    put_le(request, 1, 4);
    put_le(request + 4, PIANO_DEVAUTH_CMD_ONLINE_TOKEN, 4);
    put_le(request + 8, PAYLOAD_LEN, 4);
    encode_hex_lower(uid, 16u, request + 12);
    memcpy(request + 44, "40000002", 8);
    memcpy(request + 52, kbd_challenge, 16);
    int tok_rc = send_ta_cmd(d, PIANO_DEVAUTH_CMD_ONLINE_TOKEN, &err, &res, &st, &w1, &rsz);
    int whole = (tok_rc == 0 && rsz >= TOKEN_END);
    uint8_t nz_tok = whole ? count_nonzero(response_out + 8, 16u) : 0u;
    uint32_t end = rsz <= REQ_LEN ? rsz : REQ_LEN;
    uint8_t nz_tail = (whole && end > TOKEN_END) ? count_nonzero(response_out + TOKEN_END, end - TOKEN_END) : 0u;
    d->last_tok_nz = nz_tok;
    d->last_tail_nz = nz_tail;
    int ok = whole && (st == 0u) && (w1 == 16u) && (nz_tok > 0u);
    if (ok) {
        memcpy(host_token, response_out + 8, 16);
        ++d->tokens;
    } else {
        ++d->token_failures;
        if (whole && st == 0u && nz_tok == 0u) {
            ++d->empty_tokens;
            fail(d, StepToken, -6, err, 0);
        } else {
            fail(d, StepToken, res ? res : (int32_t)st, err, err != 0);
        }
    }
    wipe_cmd_buffers(d);
    return ok ? 0 : -5;
}

int piano_devauth_token(struct piano_devauth *d, const uint8_t uid[16], const uint8_t challenge[16], uint8_t token[16])
{
    int32_t result = 0;
    uint32_t st = 0, w1 = 0, rsz = 0;
    int err = 0, ok;
    if (!d || d->stage != DevauthLoaded || !uid || !challenge || !token) return -22;
    memset(request, 0, sizeof request);
    piano_devauth_request(uid, challenge, request);
    int rc = send_ta_cmd(d, PIANO_DEVAUTH_CMD_OFFLINE_TOKEN, &err, &result, &st, &w1, &rsz);
    int whole = (rc == 0 && rsz >= TOKEN_END);
    uint8_t nz_tok = whole ? count_nonzero(response_out + 8, 16u) : 0u;
    uint32_t end = rsz <= REQ_LEN ? rsz : REQ_LEN;
    uint8_t nz_tail = (whole && end > TOKEN_END) ? count_nonzero(response_out + TOKEN_END, end - TOKEN_END) : 0u;
    d->last_tok_nz = nz_tok;
    d->last_tail_nz = nz_tail;
    int status_ok = whole && (st == 0u) && (w1 == 16u);
    ok = status_ok && nz_tok > 0u;
    if (ok) {
        memcpy(token, response_out + 8, 16);
        ++d->tokens;
    } else {
        memset(token, 0, 16);
        ++d->token_failures;
        if (status_ok && nz_tok == 0u) {
            ++d->empty_tokens;
            fail(d, StepToken, -6, err, 0);
        } else {
            fail(d, StepToken, result ? result : (int32_t)st, err, err != 0);
        }
    }
    wipe_cmd_buffers(d);
    return ok ? 0 : -5;
}
