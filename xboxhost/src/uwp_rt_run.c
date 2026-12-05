// Entry the UWP host calls after CoreWindow Activate: force MKW_GPU=null and
// run the same boot path as desktop main(), without linking wWinMain twice.
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "heap_prof.h"
#include "host.h"
#include "platform/platform.h"
#include "players.h"

static RtConfig cfg;
static char g_report[2048];
static char player_profile[PLAT_PATH_MAX * 2];

void uwp_log_set_path(char const *path);

const RtConfig *rt_config(void) { return &cfg; }

const char *uwp_rt_last_report(void) { return g_report; }

int uwp_rt_run(char const *exefs, char const *romfs, char const *profile) {
    g_report[0] = 0;
    if (!exefs || !*exefs) {
        snprintf(g_report, sizeof g_report, "uwp_rt=fail reason=no_exefs\n");
        return 0;
    }
    if (profile && *profile) {
        char logp[PLAT_PATH_MAX];
        // profile is .../LocalState/profile → put mkw.log next to it
        char const *slash = strrchr(profile, '\\');
        if (slash) {
            size_t n = (size_t)(slash - profile);
            if (n + 9 < sizeof logp) {
                memcpy(logp, profile, n);
                memcpy(logp + n, "\\mkw.log", 9);
                uwp_log_set_path(logp);
            }
        }
    }
    plat_setenv("MKW_GPU", "null");
    plat_setenv("MKW_BOOT_SCREEN", "0");
    plat_setenv("MKW_NO_LAUNCHER", "1");
    plat_setenv("MKW_SKIP_MOVIES", "1");
    // Title looks "stuck" on null GPU (no pixels). Absolute-tick A mash (no seq_nodes.tsv needed on the APPX).
    plat_setenv("MKW_SEED", "1");
    plat_setenv("MKW_HANG_WATCH", "30");
    plat_setenv("MKW_ACQUIRE_GPU", "0");

    snprintf(g_report, sizeof g_report, "uwp_rt=init exefs=%s\n", exefs);
    mem_init();
    heap_prof_init();
    if (cfg_bool("MKW_TIMER_1MS")) plat_timer_1ms();

    cfg = (RtConfig){
        .exefs = exefs,
        .romfs = (romfs && *romfs) ? romfs : rt_default_romfs,
        .profile = (profile && *profile) ? profile : rt_default_profile,
        .gpu = "null",
        // boot=0: keep going past nvnBootstrapLoader on the null GPU (menu bring-up).
        .boot = 0,
        .seconds = 0,  // keep running; absolute A mash advances title without seqwatch
    };
    cfg.profile_base = cfg.profile;
    player_active_dir(cfg.profile, player_profile, sizeof player_profile);
    cfg.profile = player_profile;

    // Mash A every ~1 s of game ticks for ~10 min so title / confirms advance without seq_nodes.
    {
        char script_path[PLAT_PATH_MAX];
        snprintf(script_path, sizeof script_path, "%s\\press-a.txt", cfg.profile_base);
        FILE *sf = fopen(script_path, "wb");
        if (sf) {
            fputs("# UWP null-GPU: mash A after first present (60 Hz ticks)\n", sf);
            for (int t = 90; t < 60 * 60 * 10; t += 60) fprintf(sf, "%d A 12\n", t);
            fclose(sf);
            plat_setenv("MKW_INPUT_SCRIPT", script_path);
            rt_log("uwp_rt: MKW_INPUT_SCRIPT=%s (A every 60 ticks)", script_path);
        }
    }

    snprintf(g_report, sizeof g_report, "uwp_rt=start exefs=%s romfs=%s gpu=null\n", cfg.exefs, cfg.romfs);
    rt_log("uwp_rt: calling rt_boot (MKW_GPU=null)");
    rt_boot();
    snprintf(g_report, sizeof g_report, "uwp_rt=fail reason=rt_boot_returned\n");
    return 0;
}
