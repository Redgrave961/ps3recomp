#include "sceNpTrophy.h"
#include "trophy_files.h"
#include <stddef.h>
#include "../system/cellSysutil.h"
#include "../system/cellGame.h"
#include "ps3emu/guest_call.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include "../../runtime/ppu/ppu_memory.h"
#include "../guest_struct.h"

#include "../../runtime/platform/ps3_utf8_fs.h"
#ifdef _WIN32
#define PATH_SEP '\\'
#else
#define PATH_SEP '/'
#endif

#define NP_TROPHY_COMM_SIGN_MAGIC 0xB9DDE13Bu
#define TRP_HEADER_SIZE 0x40u
#define RTC_TICK_UNIX_EPOCH 62135596800000000ull

int sys_fs_translate_path(const char* ps3_path, char* host_path, int host_path_size);

static int s_trophy_initialized = 0;
static const char* s_storage_path = "gamedata/trophies";

static void trophy_adopt_gamedata_root(void)
{
    static int s_done = 0;
    if (s_done) return;
    s_done = 1;
    const char* env = getenv("PS3_GAMEDATA_ROOT");
    if (!env || !*env) return;
    const size_t n = strlen(env) + sizeof("/trophies");
    char* path = (char*)malloc(n);
    if (!path) return;
    snprintf(path, n, "%s/trophies", env);
    s_storage_path = path;
}

typedef struct {
    int        in_use;
    int        registered;
    int        read_only;
    char       name[16];
    trp_index  pack;
    trophy_set set;
    u8         unlocked[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
    u64        tick[SCE_NP_TROPHY_MAX_NUM_TROPHIES];
} TrophyContext;

typedef struct {
    int in_use;
} TrophyHandle;

static TrophyContext s_contexts[SCE_NP_TROPHY_MAX_CONTEXTS + 1];
static TrophyHandle  s_handles[SCE_NP_TROPHY_MAX_HANDLES + 1];

#define TROPHY_TOAST_CAP 16
static ps3_trophy_toast_event s_toast_q[TROPHY_TOAST_CAP];
static unsigned s_toast_head = 0, s_toast_tail = 0;
static volatile int s_toast_lock = 0;

static void toast_lock(void)
{
    while (__atomic_exchange_n(&s_toast_lock, 1, __ATOMIC_ACQUIRE)) {}
}

static void toast_unlock(void)
{
    __atomic_store_n(&s_toast_lock, 0, __ATOMIC_RELEASE);
}

static void trophy_push_toast(const TrophyContext* ctx, s32 trophyId)
{
    const trophy_def* t = trophy_set_find(&ctx->set, trophyId);
    if (!t) return;
    char entry_name[32];
    snprintf(entry_name, sizeof(entry_name), "TROP%03d.PNG", trophyId);
    size_t png_sz = 0;
    char* png = trp_read_entry_data(&ctx->pack, entry_name, &png_sz);
    ps3_trophy_toast_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = trophyId;
    ev.grade = t->grade ? t->grade : 'B';
    snprintf(ev.name, sizeof(ev.name), "%s", t->name);
    ev.png = (u8*)png;
    ev.png_size = (u32)png_sz;
    toast_lock();
    if (s_toast_tail - s_toast_head < TROPHY_TOAST_CAP) {
        s_toast_q[s_toast_tail++ % TROPHY_TOAST_CAP] = ev;
    } else {
        free(ev.png);
    }
    toast_unlock();
}

static ps3_trophy_register_cb s_on_register = NULL;
static ps3_trophy_unlock_cb   s_on_unlock = NULL;
static ps3_trophy_quiet_cb    s_is_quiet = NULL;
static ps3_trophy_frame_cb    s_on_frame = NULL;

void ps3_trophy_set_callbacks(ps3_trophy_register_cb on_register,
                              ps3_trophy_unlock_cb on_unlock,
                              ps3_trophy_quiet_cb is_quiet,
                              ps3_trophy_frame_cb on_frame)
{
    s_on_register = on_register;
    s_on_unlock = on_unlock;
    s_is_quiet = is_quiet;
    s_on_frame = on_frame;
}

int ps3_trophy_poll_toast(ps3_trophy_toast_event* out)
{
    if (s_on_frame) s_on_frame();
    if (!out) return 0;
    if (__atomic_load_n(&s_toast_head, __ATOMIC_RELAXED) == __atomic_load_n(&s_toast_tail, __ATOMIC_RELAXED))
        return 0;
    int got = 0;
    toast_lock();
    if (s_toast_head != s_toast_tail) {
        *out = s_toast_q[s_toast_head++ % TROPHY_TOAST_CAP];
        got = 1;
    }
    toast_unlock();
    return got;
}

static u64 rtc_tick_now(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return RTC_TICK_UNIX_EPOCH + (u64)ts.tv_sec * 1000000ull + (u64)ts.tv_nsec / 1000ull;
}

static void guest_put_string(u32 ea, const char* s, size_t cap)
{
    size_t n = strlen(s);
    if (n >= cap) n = cap - 1;
    memcpy(vm_base + ea, s, n);
    vm_base[ea + n] = 0;
}

static void guest_zero(u32 ea, size_t n)
{
    memset(vm_base + ea, 0, n);
}

static u32 grade_of(char ttype)
{
    switch (ttype) {
    case 'P': return SCE_NP_TROPHY_GRADE_PLATINUM;
    case 'G': return SCE_NP_TROPHY_GRADE_GOLD;
    case 'S': return SCE_NP_TROPHY_GRADE_SILVER;
    case 'B': return SCE_NP_TROPHY_GRADE_BRONZE;
    default:  return SCE_NP_TROPHY_GRADE_UNKNOWN;
    }
}

static void trophy_ensure_dir(void)
{
    trophy_adopt_gamedata_root();
    const size_t n = strlen(s_storage_path) + 1;
    char* tmp = (char*)malloc(n);
    if (!tmp) return;
    memcpy(tmp, s_storage_path, n);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            *p = '\0';
            ps3_utf8_mkdir(tmp);
            *p = PATH_SEP;
        }
    }
    ps3_utf8_mkdir(tmp);
    free(tmp);
}

static char* trophy_filepath(const TrophyContext* ctx, const char* suffix)
{
    trophy_adopt_gamedata_root();
    const size_t n = strlen(s_storage_path) + strlen(ctx->name) + strlen(suffix) + sizeof("/.json");
    char* path = (char*)malloc(n);
    if (path) snprintf(path, n, "%s/%s.json%s", s_storage_path, ctx->name, suffix);
    return path;
}

static int trophy_installed(const TrophyContext* ctx)
{
    char* path = trophy_filepath(ctx, "");
    FILE* fp = path ? ps3_utf8_fopen(path, "r") : NULL;
    free(path);
    if (!fp) return 0;
    fclose(fp);
    return 1;
}

static int trophy_write(FILE* fp, const TrophyContext* ctx)
{
    int first = 1;
    if (fprintf(fp, "{\n  \"trophies\": [") < 0) return 0;
    for (int i = 0; i < ctx->set.n; i++) {
        const int id = ctx->set.t[i].id;
        if (id < 0 || id >= SCE_NP_TROPHY_MAX_NUM_TROPHIES || !ctx->unlocked[id]) continue;
        if (fprintf(fp, "%s\n    { \"id\": %d, \"tick\": %llu }", first ? "" : ",", id,
                    (unsigned long long)ctx->tick[id]) < 0)
            return 0;
        first = 0;
    }
    return fprintf(fp, "\n  ]\n}\n") >= 0;
}

static int trophy_save(const TrophyContext* ctx)
{
    trophy_ensure_dir();
    char* filepath = trophy_filepath(ctx, "");
    char* tmp_path = trophy_filepath(ctx, ".tmp");
    int saved = 0;
    if (filepath && tmp_path) {
        FILE* fp = ps3_utf8_fopen(tmp_path, "w");
        if (fp) {
            saved = trophy_write(fp, ctx) && ps3_file_sync(fp) == 0;
            if (fclose(fp) != 0) saved = 0;
            if (saved) saved = ps3_utf8_replace_file(tmp_path, filepath) == 0;
            if (!saved) ps3_utf8_remove(tmp_path);
        }
        if (!saved) printf("[sceNpTrophy] could not save trophies to %s\n", filepath);
    }
    free(filepath);
    free(tmp_path);
    return saved;
}

static void trophy_load(TrophyContext* ctx)
{
    char line[256];
    char* filepath = trophy_filepath(ctx, "");
    FILE* fp = filepath ? ps3_utf8_fopen(filepath, "r") : NULL;
    free(filepath);
    if (!fp) return;
    while (fgets(line, sizeof(line), fp)) {
        const char* id_pos = strstr(line, "\"id\":");
        const char* tick_pos = strstr(line, "\"tick\":");
        unsigned id = 0;
        unsigned long long tick = 0;
        if (id_pos && tick_pos && sscanf(id_pos, "\"id\": %u", &id) == 1 &&
            sscanf(tick_pos, "\"tick\": %llu", &tick) == 1 && id < SCE_NP_TROPHY_MAX_NUM_TROPHIES) {
            ctx->unlocked[id] = 1;
            ctx->tick[id] = tick;
        }
    }
    fclose(fp);
}

static int trophy_pack_open(TrophyContext* ctx)
{
    const char* boot = cellGame_get_boot_path();
    char app[512] = "/dev_bdvd/PS3_GAME/";
    int from_hdd0 = 0;
    if (boot && !strncmp(boot, "/dev_hdd0/game/", 15)) {
        const char* usrdir = strstr(boot + 15, "/USRDIR/");
        if (usrdir && (size_t)(usrdir - boot) + 2 < sizeof(app)) {
            memcpy(app, boot, (size_t)(usrdir - boot) + 1);
            app[usrdir - boot + 1] = 0;
            from_hdd0 = 1;
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        char guest[640], host[1024];
        snprintf(guest, sizeof(guest), "%sTROPDIR/%s/TROPHY.TRP",
                 pass == 0 ? app : "/dev_bdvd/PS3_GAME/", ctx->name);
        if (sys_fs_translate_path(guest, host, (int)sizeof(host)) && trp_open(host, &ctx->pack)) {
            printf("[sceNpTrophy] trophy pack %s\n", guest);
            return 1;
        }
        if (!from_hdd0) break;
    }
    return 0;
}

static void trophy_set_open(TrophyContext* ctx)
{
    char lang_file[32];
    snprintf(lang_file, sizeof(lang_file), "TROP_%02d.SFM", (int)ps3_sysutil_language());
    trophy_set_load(&ctx->set, &ctx->pack, lang_file);
}

static s32 trophy_get_context(SceNpTrophyContext context, SceNpTrophyHandle handle,
                              int writeable, TrophyContext** out)
{
    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!s_contexts[context].in_use)
        return (s32)SCE_NP_TROPHY_ERROR_UNKNOWN_CONTEXT;
    if (writeable && s_contexts[context].read_only)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_CONTEXT;
    if (handle <= 0 || handle > SCE_NP_TROPHY_MAX_HANDLES)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!s_handles[handle].in_use)
        return (s32)SCE_NP_TROPHY_ERROR_UNKNOWN_HANDLE;
    *out = &s_contexts[context];
    return CELL_OK;
}

static s32 trophy_platinum_unlocked_by(const TrophyContext* ctx, s32 trophyId)
{
    const trophy_def* d = trophy_set_find(&ctx->set,trophyId);
    if (!d || d->pid < 0 || d->pid >= SCE_NP_TROPHY_MAX_NUM_TROPHIES || ctx->unlocked[d->pid])
        return SCE_NP_TROPHY_INVALID_TROPHY_ID;
    for (int i = 0; i < ctx->set.n; i++) {
        const trophy_def* t = &ctx->set.t[i];
        if (t->pid == d->pid && (t->id < 0 || t->id >= SCE_NP_TROPHY_MAX_NUM_TROPHIES || !ctx->unlocked[t->id]))
            return SCE_NP_TROPHY_INVALID_TROPHY_ID;
    }
    return d->pid;
}

s32 sceNpTrophyInit(void* poolPtr, u32 poolSize, u32 containerId, u64 options)
{
    (void)poolPtr; (void)poolSize; (void)containerId;
    if (options > 0)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_SUPPORTED;
    if (s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_ALREADY_INITIALIZED;
    memset(s_contexts, 0, sizeof(s_contexts));
    memset(s_handles, 0, sizeof(s_handles));
    s_trophy_initialized = 1;
    return CELL_OK;
}

s32 sceNpTrophyTerm(void)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    memset(s_contexts, 0, sizeof(s_contexts));
    memset(s_handles, 0, sizeof(s_handles));
    s_trophy_initialized = 0;
    return CELL_OK;
}

s32 sceNpTrophyCreateContext(SceNpTrophyContext* context,
                             const SceNpCommunicationId* commId,
                             const SceNpCommunicationSignature* commSign,
                             u64 options)
{
    if (!commSign)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (!context || !commId)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (options > SCE_NP_TROPHY_OPTIONS_CREATE_CONTEXT_READ_ONLY)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_SUPPORTED;

    const u32 id_ea = GUEST_EA(commId);
    const u32 sign_ea = GUEST_EA(commSign);
    const u8 num = vm_read8(id_ea + offsetof(SceNpCommunicationId, num));
    if (num > 99)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_NP_COMM_ID;
    if (vm_read32(sign_ea) != NP_TROPHY_COMM_SIGN_MAGIC || vm_read16(sign_ea + 4) != 0x100)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_NP_COMM_ID;
    for (u32 i = 6; i < 12; i++)
        if (vm_read8(sign_ea + i))
            return (s32)SCE_NP_TROPHY_ERROR_INVALID_NP_COMM_ID;

    char data[SCE_NP_COMMUNICATION_ID_MAX_LENGTH + 1];
    memcpy(data, vm_base + id_ea, SCE_NP_COMMUNICATION_ID_MAX_LENGTH);
    data[SCE_NP_COMMUNICATION_ID_MAX_LENGTH] = 0;

    for (s32 i = 1; i <= SCE_NP_TROPHY_MAX_CONTEXTS; i++) {
        if (s_contexts[i].in_use) continue;
        memset(&s_contexts[i], 0, sizeof(TrophyContext));
        s_contexts[i].in_use = 1;
        s_contexts[i].read_only = options == SCE_NP_TROPHY_OPTIONS_CREATE_CONTEXT_READ_ONLY;
        snprintf(s_contexts[i].name, sizeof(s_contexts[i].name), "%s_%02u", data, (unsigned)num);
        vm_write32(GUEST_EA(context), (u32)i);
        printf("[sceNpTrophy] CreateContext(%s) -> ctx=%d\n", s_contexts[i].name, i);
        return CELL_OK;
    }
    return (s32)SCE_NP_TROPHY_ERROR_EXCEEDS_MAX;
}

s32 sceNpTrophyDestroyContext(SceNpTrophyContext context)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (context <= 0 || context > SCE_NP_TROPHY_MAX_CONTEXTS)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!s_contexts[context].in_use)
        return (s32)SCE_NP_TROPHY_ERROR_UNKNOWN_CONTEXT;
    s_contexts[context].in_use = 0;
    return CELL_OK;
}

s32 sceNpTrophyCreateHandle(SceNpTrophyHandle* handle)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (!handle)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    for (s32 i = 1; i <= SCE_NP_TROPHY_MAX_HANDLES; i++) {
        if (s_handles[i].in_use) continue;
        s_handles[i].in_use = 1;
        vm_write32(GUEST_EA(handle), (u32)i);
        return CELL_OK;
    }
    return (s32)SCE_NP_TROPHY_ERROR_EXCEEDS_MAX;
}

s32 sceNpTrophyDestroyHandle(SceNpTrophyHandle handle)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    if (handle <= 0 || handle > SCE_NP_TROPHY_MAX_HANDLES)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!s_handles[handle].in_use)
        return (s32)SCE_NP_TROPHY_ERROR_UNKNOWN_HANDLE;
    s_handles[handle].in_use = 0;
    return CELL_OK;
}

s32 sceNpTrophyRegisterContext(SceNpTrophyContext context,
                               SceNpTrophyHandle handle,
                               u32 statusCb,
                               u32 arg,
                               u64 options)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 1, &ctx);
    if (err) return err;
    if (!statusCb)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (options > SCE_NP_TROPHY_OPTIONS_REGISTER_CONTEXT_SHOW_ERROR_EXIT)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_SUPPORTED;

    if (!trophy_pack_open(ctx)) {
        printf("[sceNpTrophy] RegisterContext(%s): no TROPHY.TRP\n", ctx->name);
        return (s32)SCE_NP_TROPHY_ERROR_CONF_DOES_NOT_EXIST;
    }

    const u32 status = trophy_installed(ctx) ? SCE_NP_TROPHY_STATUS_INSTALLED
                                             : SCE_NP_TROPHY_STATUS_NOT_INSTALLED;
    uint64_t r3 = 0;
    if (!ppu_guest_call_ct_checked(vm_read32(statusCb), vm_read32(statusCb + 4),
                                   (u32)context, status, 0, 0, arg, 0, 0, 0, &r3))
        return (s32)SCE_NP_TROPHY_ERROR_UNKNOWN;
    if ((s32)(u32)r3 < 0)
        return (s32)SCE_NP_TROPHY_ERROR_PROCESSING_ABORTED;

    err = trophy_get_context(context, handle, 1, &ctx);
    if (err) return err;

    trophy_set_open(ctx);
    if (ctx->set.n <= 0 || ctx->set.n > SCE_NP_TROPHY_MAX_NUM_TROPHIES) {
        printf("[sceNpTrophy] RegisterContext(%s): %s holds no usable trophy list\n", ctx->name, ctx->pack.path);
        return (s32)SCE_NP_TROPHY_ERROR_ILLEGAL_UPDATE;
    }
    memset(ctx->unlocked, 0, sizeof(ctx->unlocked));
    memset(ctx->tick, 0, sizeof(ctx->tick));
    trophy_load(ctx);
    if (!trophy_save(ctx))
        return (s32)SCE_NP_TROPHY_ERROR_ILLEGAL_UPDATE;
    ctx->registered = 1;
    printf("[sceNpTrophy] RegisterContext(%s): %d trophies, \"%s\"\n", ctx->name, ctx->set.n, ctx->set.title);
    if (s_on_register) {
        trophy_set* english = (trophy_set*)malloc(sizeof *english);
        if (english) trophy_set_load(english, &ctx->pack, "TROP_01.SFM");
        for (int i = 0; i < ctx->set.n; i++) {
            const trophy_def* td = &ctx->set.t[i];
            const trophy_def* en = english ? trophy_set_find(english, td->id) : NULL;
            const trophy_def* text = en && en->name[0] ? en : td;
            if (td->id >= 0 && td->id < SCE_NP_TROPHY_MAX_NUM_TROPHIES)
                s_on_register(td->id, text->name, text->detail, td->grade, ctx->unlocked[td->id] ? 1 : 0);
        }
        free(english);
    }

    const s32 progress = ctx->set.n - 1;
    const struct { u32 status; s32 total; } steps[] = {
        { SCE_NP_TROPHY_STATUS_PROCESSING_SETUP,    3 },
        { SCE_NP_TROPHY_STATUS_PROCESSING_PROGRESS, progress },
        { SCE_NP_TROPHY_STATUS_PROCESSING_FINALIZE, (progress > 9 ? progress : 9) - 5 },
        { SCE_NP_TROPHY_STATUS_PROCESSING_COMPLETE, 0 },
    };
    for (unsigned s = 0; s < sizeof(steps) / sizeof(steps[0]); s++) {
        for (s32 done = 0; done <= steps[s].total; done++) {
            const u64 args[8] = { (u32)context, steps[s].status, (u64)(u32)done,
                                  (u64)(u32)steps[s].total, arg, 0, 0, 0 };
            if (cellSysutilQueueGuestCallbackArgs(statusCb, args) != CELL_OK)
                return (s32)SCE_NP_TROPHY_ERROR_OUT_OF_MEMORY;
        }
    }
    return CELL_OK;
}

s32 sceNpTrophyGetRequiredDiskSpace(SceNpTrophyContext context,
                                    SceNpTrophyHandle handle,
                                    u64* reqSpace, u64 options)
{
    if (options > 0)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_SUPPORTED;
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 0, &ctx);
    if (err) return err;
    if (!reqSpace)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    u64 space = 0;
    if (!trophy_installed(ctx)) {
        if (!trophy_pack_open(ctx))
            return (s32)SCE_NP_TROPHY_ERROR_CONF_DOES_NOT_EXIST;
        space = ctx->pack.file_size - TRP_HEADER_SIZE -
                (u64)ctx->pack.entry_count * ctx->pack.entry_size;
    }
    vm_write64(GUEST_EA(reqSpace), space);
    return CELL_OK;
}

s32 sceNpTrophyGetGameInfo(SceNpTrophyContext context,
                           SceNpTrophyHandle handle,
                           SceNpTrophyGameDetails* details,
                           SceNpTrophyGameData* data)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 0, &ctx);
    if (err) return err;
    if (!ctx->registered)
        return (s32)SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;
    if (!details && !data)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;

    u32 count[5] = {0}, unlocked[5] = {0};
    for (int i = 0; i < ctx->set.n; i++) {
        const trophy_def* t = &ctx->set.t[i];
        const u32 g = grade_of(t->grade);
        count[0]++;
        if (g) count[g]++;
        if (t->id >= 0 && t->id < SCE_NP_TROPHY_MAX_NUM_TROPHIES && ctx->unlocked[t->id]) {
            unlocked[0]++;
            if (g) unlocked[g]++;
        }
    }

    if (details) {
        const u32 ea = GUEST_EA(details);
        guest_zero(ea, sizeof(SceNpTrophyGameDetails));
        vm_write32(ea + offsetof(SceNpTrophyGameDetails, numTrophies), count[0]);
        vm_write32(ea + offsetof(SceNpTrophyGameDetails, numPlatinum), count[SCE_NP_TROPHY_GRADE_PLATINUM]);
        vm_write32(ea + offsetof(SceNpTrophyGameDetails, numGold), count[SCE_NP_TROPHY_GRADE_GOLD]);
        vm_write32(ea + offsetof(SceNpTrophyGameDetails, numSilver), count[SCE_NP_TROPHY_GRADE_SILVER]);
        vm_write32(ea + offsetof(SceNpTrophyGameDetails, numBronze), count[SCE_NP_TROPHY_GRADE_BRONZE]);
        guest_put_string(ea + offsetof(SceNpTrophyGameDetails, title), ctx->set.title,
                         SCE_NP_TROPHY_GAME_TITLE_MAX_SIZE);
        guest_put_string(ea + offsetof(SceNpTrophyGameDetails, description), ctx->set.title_detail,
                         SCE_NP_TROPHY_GAME_DESC_MAX_SIZE);
    }
    if (data) {
        const u32 ea = GUEST_EA(data);
        vm_write32(ea + offsetof(SceNpTrophyGameData, unlockedTrophies), unlocked[0]);
        vm_write32(ea + offsetof(SceNpTrophyGameData, unlockedPlatinum), unlocked[SCE_NP_TROPHY_GRADE_PLATINUM]);
        vm_write32(ea + offsetof(SceNpTrophyGameData, unlockedGold), unlocked[SCE_NP_TROPHY_GRADE_GOLD]);
        vm_write32(ea + offsetof(SceNpTrophyGameData, unlockedSilver), unlocked[SCE_NP_TROPHY_GRADE_SILVER]);
        vm_write32(ea + offsetof(SceNpTrophyGameData, unlockedBronze), unlocked[SCE_NP_TROPHY_GRADE_BRONZE]);
    }
    return CELL_OK;
}

s32 sceNpTrophyGetTrophyInfo(SceNpTrophyContext context,
                             SceNpTrophyHandle handle,
                             SceNpTrophyId trophyId,
                             SceNpTrophyDetails* details,
                             SceNpTrophyData* data)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 0, &ctx);
    if (err) return err;
    if (!details && !data)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!ctx->registered)
        return (s32)SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    const trophy_def* t = trophy_set_find(&ctx->set,trophyId);
    if (!t || trophyId >= SCE_NP_TROPHY_MAX_NUM_TROPHIES)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    const int unlocked = ctx->unlocked[trophyId];
    if (t->hidden && !unlocked)
        return (s32)SCE_NP_TROPHY_ERROR_HIDDEN;

    if (details) {
        const u32 ea = GUEST_EA(details);
        guest_zero(ea, sizeof(SceNpTrophyDetails));
        vm_write32(ea + offsetof(SceNpTrophyDetails, trophyId), (u32)trophyId);
        vm_write32(ea + offsetof(SceNpTrophyDetails, trophyGrade), grade_of(t->grade));
        guest_put_string(ea + offsetof(SceNpTrophyDetails, name), t->name, SCE_NP_TROPHY_NAME_MAX_SIZE);
        guest_put_string(ea + offsetof(SceNpTrophyDetails, description), t->detail, SCE_NP_TROPHY_DESC_MAX_SIZE);
        vm_write8(ea + offsetof(SceNpTrophyDetails, hidden), t->hidden ? 1 : 0);
    }
    if (data) {
        const u32 ea = GUEST_EA(data);
        guest_zero(ea, sizeof(SceNpTrophyData));
        vm_write64(ea + offsetof(SceNpTrophyData, timestamp), ctx->tick[trophyId]);
        vm_write32(ea + offsetof(SceNpTrophyData, trophyId), (u32)trophyId);
        vm_write8(ea + offsetof(SceNpTrophyData, unlocked), unlocked ? 1 : 0);
    }
    return CELL_OK;
}

s32 sceNpTrophyUnlockTrophy(SceNpTrophyContext context,
                            SceNpTrophyHandle handle,
                            SceNpTrophyId trophyId,
                            SceNpTrophyId* platinumId)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 1, &ctx);
    if (err) return err;
    if (!ctx->registered)
        return (s32)SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    const trophy_def* t = trophy_set_find(&ctx->set,trophyId);
    if (trophyId < 0 || trophyId >= ctx->set.n || trophyId >= SCE_NP_TROPHY_MAX_NUM_TROPHIES || !t)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    if (grade_of(t->grade) == SCE_NP_TROPHY_GRADE_PLATINUM)
        return (s32)SCE_NP_TROPHY_ERROR_CANNOT_UNLOCK_PLATINUM;
    if (ctx->unlocked[trophyId])
        return (s32)SCE_NP_TROPHY_ERROR_ALREADY_UNLOCKED;

    const u64 now = rtc_tick_now();
    ctx->unlocked[trophyId] = 1;
    ctx->tick[trophyId] = now;
    printf("[sceNpTrophy] trophy %d unlocked: %s\n", trophyId, t->name);
    if (!s_is_quiet || !s_is_quiet())
        trophy_push_toast(ctx, trophyId);
    if (s_on_unlock)
        s_on_unlock(trophyId);

    const s32 plat = trophy_platinum_unlocked_by(ctx, trophyId);
    if (plat != SCE_NP_TROPHY_INVALID_TROPHY_ID) {
        ctx->unlocked[plat] = 1;
        ctx->tick[plat] = now;
        printf("[sceNpTrophy] platinum trophy %d unlocked\n", plat);
        if (!s_is_quiet || !s_is_quiet())
            trophy_push_toast(ctx, plat);
        if (s_on_unlock)
            s_on_unlock(plat);
    }
    if (platinumId)
        vm_write32(GUEST_EA(platinumId), (u32)plat);
    trophy_save(ctx);
    return CELL_OK;
}

s32 sceNpTrophyGetTrophyUnlockState(SceNpTrophyContext context,
                                    SceNpTrophyHandle handle,
                                    SceNpTrophyFlagArray* flags,
                                    u32* count)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 0, &ctx);
    if (err) return err;
    if (!flags || !count)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    if (!ctx->registered)
        return (s32)SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;

    const u32 n = (u32)ctx->set.n;
    vm_write32(GUEST_EA(count), n);
    u32 bits[SCE_NP_TROPHY_MAX_NUM_TROPHIES / 32] = {0};
    for (u32 id = 0; id < n && id < SCE_NP_TROPHY_MAX_NUM_TROPHIES; id++)
        if (ctx->unlocked[id])
            bits[id / 32] |= 1u << (id % 32);
    const u32 ea = GUEST_EA(flags);
    for (u32 w = 0; w < SCE_NP_TROPHY_MAX_NUM_TROPHIES / 32; w++)
        vm_write32(ea + w * 4, bits[w]);
    return CELL_OK;
}

static s32 trophy_read_icon(const TrophyContext* ctx, const char* entry_name, void* buffer, u32* size)
{
    if (!size)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    const trp_entry* e = trp_find_entry(&ctx->pack, entry_name);
    if (!e)
        return (s32)SCE_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    const u32 need = (u32)e->size;
    const u32 size_ea = GUEST_EA(size);
    if (!buffer) {
        vm_write32(size_ea, need);
        return CELL_OK;
    }
    const u32 cap = vm_read32(size_ea);
    vm_write32(size_ea, need);
    if (cap < need)
        return (s32)SCE_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    size_t got = 0;
    char* png = trp_read_entry_data(&ctx->pack, entry_name, &got);
    if (!png || got != need) {
        free(png);
        return (s32)SCE_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    }
    memcpy(vm_base + GUEST_EA(buffer), png, need);
    free(png);
    return CELL_OK;
}

s32 sceNpTrophyGetGameIcon(SceNpTrophyContext context,
                           SceNpTrophyHandle handle,
                           void* buffer,
                           u32* size)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 0, &ctx);
    if (err) return err;
    if (!ctx->registered)
        return (s32)SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;
    return trophy_read_icon(ctx, "ICON0.PNG", buffer, size);
}

s32 sceNpTrophyGetTrophyIcon(SceNpTrophyContext context,
                             SceNpTrophyHandle handle,
                             SceNpTrophyId trophyId,
                             void* buffer,
                             u32* size)
{
    if (!s_trophy_initialized)
        return (s32)SCE_NP_TROPHY_ERROR_NOT_INITIALIZED;
    TrophyContext* ctx;
    s32 err = trophy_get_context(context, handle, 0, &ctx);
    if (err) return err;
    if (!ctx->registered)
        return (s32)SCE_NP_TROPHY_ERROR_CONTEXT_NOT_REGISTERED;
    const trophy_def* t = trophy_set_find(&ctx->set,trophyId);
    if (!t || trophyId < 0 || trophyId >= SCE_NP_TROPHY_MAX_NUM_TROPHIES)
        return (s32)SCE_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    if (t->hidden && !ctx->unlocked[trophyId])
        return (s32)SCE_NP_TROPHY_ERROR_HIDDEN;
    char entry_name[32];
    snprintf(entry_name, sizeof(entry_name), "TROP%03d.PNG", trophyId);
    return trophy_read_icon(ctx, entry_name, buffer, size);
}

