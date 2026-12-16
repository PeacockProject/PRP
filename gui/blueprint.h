/* blueprint.h — declarative flavor install/config blueprints (see
 * peacock-ports/blueprints/SCHEMA.md). Pure data + logic + action execution, NO LVGL — so this
 * same unit backs the PRP installer wizard, the base first-boot OOBE, and the builder's headless
 * `--apply` mode. The LVGL rendering/capture of fields lives in the UI caller (prp_wizard.c). */
#ifndef PRP_BLUEPRINT_H
#define PRP_BLUEPRINT_H

#include <stddef.h>
#include <sys/types.h>

typedef enum {
	BP_FIELD_DROPDOWN,
	BP_FIELD_TEXT,
	BP_FIELD_PASSWORD,
	BP_FIELD_TOGGLE,
	BP_FIELD_INFO,
} bp_field_type;

typedef struct {
	char *option;
	char *capability;
} bp_option_req;

typedef struct {
	char *key;          /* answer key; NULL for info fields */
	bp_field_type type;
	char *label;
	char *options;      /* dropdown: newline-joined (lv_dropdown format); else NULL */
	char *def;          /* default value; may contain ${other_key} templating */
	char *placeholder;  /* text/password hint; else NULL */
	char *validate;     /* POSIX ERE checked on capture; else NULL */
	char *when;         /* per-field show-if expression; else NULL */
	char *catalog;      /* shared catalog section: "desktop" | "login"; else NULL */
	int required;
	bp_option_req *option_reqs; /* per-option capability gates; may be empty */
	size_t n_option_reqs;
} bp_field;

typedef enum { BP_PHASE_INSTALL, BP_PHASE_OOBE } bp_phase;

typedef struct {
	char *id;
	bp_phase phase;
	char *title;
	char *description;   /* step description text shown in the UI; else NULL */
	char *when;          /* stage show-if; else NULL */
	int hidden;          /* apply-only stage: no wizard page, no STEP line */
	char **requires;     /* stage ids that must be done first */
	size_t n_requires;
	bp_field *fields;
	size_t n_fields;
	/* The TOML is declarative: a stage names a `script` (a .sh shipped in the flavor folder,
	 * fetched + minisign-verified, then run) rather than inlining shell. `action` (inline) is
	 * still accepted for trivial steps. `script` is stored here as action_script. */
	char *action;        /* inline POSIX sh; else NULL */
	char *action_script; /* script filename, relative to the flavor folder; else NULL */
} bp_stage;

typedef struct {
	char *name;
	char *probe;        /* shell command; capability is present when it exits 0 */
	int available;      /* evaluated by bp_load() */
} bp_capability;

/* ---- shared catalog (blueprints/catalog/desktops.toml) ----
 * One signed file lists every desktop/login option and the packages that
 * supply it per flavor. configure.toml fields bind to it with `catalog =
 * "desktop"|"login"`; the runner fills their options from this data instead of
 * repeating the same dropdown in every flavor. */
typedef struct {
	char *flavor;
	char *packages;     /* space-joined package list; never NULL */
} bp_flavor_packages;

typedef struct {
	char *flavor;
	char *value;
} bp_flavor_value;

typedef struct {
	char *id;
	char *label;        /* UI string and stored answer value */
	char *session;      /* helper session id: xfce, phosh, plasma-mobile, … */
	char *preview;      /* image URL (absolute or relative to the catalog dir) */
	int mobile;         /* run the mobile helper/autologin stage */
	char **requires;    /* capability names from [capabilities] */
	size_t n_requires;
	bp_flavor_packages *packages; /* distro repo packages, by flavor */
	size_t n_packages;
	bp_flavor_packages *native;   /* Peacock native repo packages, by flavor */
	size_t n_native;
	bp_flavor_packages *fallback; /* optional second set (Fedora group fallback) */
	size_t n_fallback;
	bp_flavor_value *service;     /* login only: service name by flavor */
	size_t n_service;
	bp_flavor_value *binary;      /* login only: binary path by flavor */
	size_t n_binary;
} bp_catalog_entry;

typedef struct {
	int schema;
	char *id;
	bp_catalog_entry *desktops;
	size_t n_desktops;
	bp_catalog_entry *logins;
	size_t n_logins;
} bp_catalog;

typedef struct {
	int schema;
	char *kind;          /* "install" | "oobe" */
	char *flavor;
	char *title;
	/* [archive] — a downloadable flavor tarball + its digest (for install blueprints). The TOML is
	 * signed, so the digest is trusted: the download is verified against it before extraction. */
	char *archive_url;
	char *archive_sha256;
	/* [catalog] — channel-root-relative path of the shared desktop/login catalog. */
	char *catalog_file;
	/* Loaded by bp_bind_catalog(); owned by this blueprint. */
	bp_catalog *catalog;
	/* [capabilities] — named probes (e.g. `accel`) used to gate dropdown options. Evaluated at
	 * load time; the result is exported to stage scripts as $cap_<name> / $BP_CAP_<NAME>. */
	bp_capability *capabilities;
	size_t n_capabilities;
	bp_stage *stages;
	size_t n_stages;
} bp_blueprint;

/* PRP devices have no writable RTC, so the clock can start at 1970 and HTTPS fetches then fail
 * certificate validation ("not yet valid"). Runs `prp-ntp sync`, best effort, when the clock is
 * before 2024-01-01. No-op when the clock is already valid or NTP is disabled/missing. */
void bp_clock_sync(void);

/* ---- fetch + verify (feather NOT involved — it stays a package manager) ----
 * Download `url` (and `url`.sig`) via curl/wget to `out_path`, then verify the minisign signature
 * against `pubkey_path` in-process (bp_verify). Returns 0 only on a verified download.
 * Syncs the clock first (see bp_clock_sync) because the mirror's certificate is time-validated. */
int bp_fetch_verify(const char *url, const char *pubkey_path, const char *out_path,
                    char *err, size_t errsz);

/* Fetch + verify <base_url>/index.toml and write the available canonical flavor ids (one per
 * line, lv_dropdown format) into `out`. Ids, not display names: callers use these for /flavors
 * paths, URLs and command arguments, and the mirror is case-sensitive. The flavor list is thus
 * served from genmirror — adding a flavor needs no client rebuild. Returns the flavor count, or
 * -1 on failure. */
int bp_fetch_flavors(const char *base_url, const char *pubkey_path, char *out, size_t outcap,
                     char *err, size_t errsz);

/* Run the flavor-index fetch in a forked self-exec helper so the LVGL thread never blocks.
 * The helper is `/proc/self/exe --fetch-flavors <base_url> <pubkey_path> <out_path>`; bailing
 * out of the current process avoids running crypto/stdio in a fork child under pthread draw
 * units. Returns the helper pid, or -1 on fork failure. The caller polls waitpid(WNOHANG),
 * then calls bp_fetch_flavors_read() to parse the helper's result file. */
pid_t bp_fetch_flavors_async(const char *base_url, const char *pubkey_path, const char *out_path);

/* Read the result written by the fetch helper. On success copies the newline-separated canonical
 * flavor ids into out and returns the count. On failure copies the helper's cause into err and
 * returns -1. */
int bp_fetch_flavors_read(const char *out_path, char *out, size_t outcap, char *err, size_t errsz);

/* Early-mode entry (`--fetch-flavors`): fetch+verify the index and write either `OK` plus the
 * flavor list or `ERR` plus the error to out_path. Returns 0 on success, -1 on failure. */
int bp_fetch_flavors_file(const char *base_url, const char *pubkey_path, const char *out_path);

/* ---- blueprint load/free ---- */
/* Parse a blueprint TOML. Returns NULL on error with errbuf filled. */
bp_blueprint *bp_load(const char *path, char *errbuf, size_t errbufsz);
void bp_free(bp_blueprint *bp);

/* ---- shared catalog ---- */
/* Parse blueprints/catalog/desktops.toml. Returns NULL on error with err filled. */
bp_catalog *bp_catalog_load(const char *path, char *err, size_t errsz);
void bp_catalog_free(bp_catalog *c);
/* Find an entry by its stored label ("XFCE", "SDDM"). NULL when absent. */
const bp_catalog_entry *bp_catalog_lookup(const bp_catalog *c, const char *kind,
                                          const char *label);
/* Whether the entry has distro or native packages for `flavor` (and may be offered). */
int bp_catalog_entry_available(const bp_catalog_entry *e, const char *flavor);
/* Path/URL helpers. `file` is the [catalog] file value ("catalog/desktops.toml").
 * Local: <blueprint_dir>/../<file> (the channel root owns catalog/).
 * Remote: the parent of the flavor base URL + /<file>. */
int bp_catalog_local_path(const char *blueprint_dir, const char *file,
                          char *out, size_t outsz);
int bp_catalog_url(const char *base_url, const char *file, char *out, size_t outsz);
/* Load the catalog and bind every field with `catalog = ...` to it. Fills dropdown options
 * filtered by this blueprint's flavor + capabilities, and records catalog `requires` as option
 * gates so --apply re-checks them. The catalog becomes owned by bp. Returns 0 on success. */
int bp_bind_catalog(bp_blueprint *bp, const char *catalog_path, char *err, size_t errsz);

/* ---- capabilities ----
 * bp_load() evaluates every [capabilities] probe and filters gated dropdown options, so the UI
 * never offers an option this device cannot run. A capability that is not declared is treated as
 * unavailable (fail closed). */
int bp_capability_available(const bp_blueprint *bp, const char *name);
int bp_field_option_allowed(const bp_blueprint *bp, const bp_field *f, const char *option);
/* Set BP_CAP_<NAME> and cap_<name> to 1/0 for every declared capability. */
void bp_capability_env(const bp_blueprint *bp);

/* Stages of `phase`, topologically ordered by `requires`. Fills `out` (caller-provided array of
 * at least bp->n_stages pointers); returns the count placed. */
size_t bp_phase_order(const bp_blueprint *bp, bp_phase phase, const bp_stage **out);

/* ---- answers store (/var/lib/peacock/oobe/answers.toml) ---- */
typedef struct {
	char *flavor;
	int install_done;
	int oobe_done;
	char **keys;
	char **vals;
	char **st_ids;       /* stage_status ids */
	char **st_vals;      /* "done"|"pending"|"skipped" */
	size_t n, st_n, cap, st_cap;
} bp_answers;

bp_answers *bp_answers_load(const char *path); /* never NULL; empty store if file absent */
int bp_answers_save(const bp_answers *a, const char *path);
void bp_answers_free(bp_answers *a);
const char *bp_answers_get(const bp_answers *a, const char *key); /* NULL if unset */
void bp_answers_set(bp_answers *a, const char *key, const char *val); /* "" stored; password keys excluded by caller */
const char *bp_stage_status(const bp_answers *a, const char *id);    /* NULL if unset */
void bp_set_stage_status(bp_answers *a, const char *id, const char *status);

/* ---- expression + templating over the answers ---- */
/* `key OP value` (OP == / !=) joined by && / ||; "" or NULL => shown (1). */
int bp_when_eval(const char *expr, const bp_answers *a);
/* Expand ${key} from the answers; returns a malloc'd string (caller frees). */
char *bp_expand(const char *s, const bp_answers *a);
/* Validate `val` against a POSIX ERE; 1 if ok or regex NULL/empty. */
int bp_validate(const char *regex, const char *val);
/* Reject a captured dropdown answer whose option is gated by an unavailable capability. Returns
 * 0 when every answered option is allowed, -1 with `err` filled otherwise. */
int bp_answers_check_capabilities(const bp_blueprint *bp, const bp_answers *a,
                                  char *err, size_t errsz);

/* Export the selected desktop/login as BP_DESKTOP_* / BP_DM_* in the CURRENT process. Called in
 * the stage child right before exec so scripts see resolved packages/services. */
void bp_catalog_selection_env(const bp_blueprint *bp, const bp_answers *a);

/* Rewrite catalog-bound answers to their stored labels. The UI stores labels, but the builder and
 * `--set` pass stable lowercase ids ("xfce", "plasma", "sddm"); normalizing before capability
 * checks and env export keeps both paths consistent. Unknown/`none` answers are left untouched. */
void bp_canonicalize_catalog_answers(const bp_blueprint *bp, bp_answers *a);

/* ---- action execution (headless-capable; no LVGL) ----
 * Runs the stage's action/action_script under /bin/sh with: a sourced preamble defining
 * run_in_target() = `chroot "$ROOT" "$@"` and bp_log/bp_progress/bp_fail (which print the
 * STEP/PROGRESS/LOG/ERROR line-protocol), ROOT=<root>, and every answer as ANS_<key>. Password
 * values are injected from `secrets` (parallel key/val arrays) for THIS run only, never persisted.
 * Output lines are written to `sink_fd` (the UI parses them; pass STDOUT_FILENO for headless).
 * `scripts_dir` is where action_script paths resolve. Returns 0 on success. */
int bp_run_stage_action(const bp_blueprint *bp, const bp_stage *st, const bp_answers *a,
                        const char *root, const char *scripts_dir,
                        char *const *secret_keys, char *const *secret_vals, size_t n_secrets,
                        int sink_fd);

#endif /* PRP_BLUEPRINT_H */
