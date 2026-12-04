#ifndef PRP_FLAVOR_UI_H
#define PRP_FLAVOR_UI_H

// PRP flavor manager overlay: list installed flavors, set the boot default,
// remove a flavor, and add another from the signed blueprint index. Backed by
// /usr/bin/prp-flavor; the actual install/removal work stays out of the UI.
typedef struct {
    int screen_w;
    int screen_h;
    int scale_pct;
    const char *blueprint_base_url; // genmirror blueprints base (for the add picker)
    const char *blueprint_pubkey;   // /etc/feather/genmirror.pub
    void (*run_cmd)(const char *cmd); // backend async runner (device: start_cmd)
    int demo;                       // host simulator: show sample flavors when no base
} prp_flavor_cfg_t;

void prp_flavor_show(const prp_flavor_cfg_t *cfg);

#endif // PRP_FLAVOR_UI_H
