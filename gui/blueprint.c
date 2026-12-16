/* blueprint.c — see blueprint.h. Pure logic, no LVGL. */
#define _POSIX_C_SOURCE 200809L
#include "blueprint.h"
#include "toml.h"
#include "bp_verify.h"

#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>

extern char **environ;

/* Defined below; the capability answer check runs before the answers-store section. */
const char *bp_answers_get(const bp_answers *a, const char *key);

/* ---- small helpers ---- */
static char *xdup(const char *s) { return s ? strdup(s) : NULL; }

/* Owned string for table key, or NULL. tomlc99 returns a malloc'd .u.s we take ownership of. */
static char *tstr(toml_table_t *t, const char *k) {
	toml_datum_t d = toml_string_in(t, k);
	return d.ok ? d.u.s : NULL;
}

static bp_field_type field_type(const char *ty) {
	if (!ty) return BP_FIELD_TEXT;
	if (!strcmp(ty, "dropdown")) return BP_FIELD_DROPDOWN;
	if (!strcmp(ty, "password")) return BP_FIELD_PASSWORD;
	if (!strcmp(ty, "toggle"))   return BP_FIELD_TOGGLE;
	if (!strcmp(ty, "info"))     return BP_FIELD_INFO;
	return BP_FIELD_TEXT;
}

/* Join a TOML array of strings into a newline-separated list (lv_dropdown options format). */
static char *join_opts(toml_array_t *arr) {
	int n = toml_array_nelem(arr);
	size_t cap = 1;
	char *out = malloc(cap);
	out[0] = '\0';
	size_t len = 0;
	for (int i = 0; i < n; i++) {
		toml_datum_t d = toml_string_at(arr, i);
		if (!d.ok) continue;
		size_t add = strlen(d.u.s) + 1; /* +1 for '\n' or NUL */
		out = realloc(out, len + add + 1);
		if (len) out[len++] = '\n';
		memcpy(out + len, d.u.s, strlen(d.u.s));
		len += strlen(d.u.s);
		out[len] = '\0';
		free(d.u.s);
	}
	return out;
}

/* ---- capabilities ---- */
static int probe_ok(const char *cmd) {
	if (!cmd || !*cmd) return 0;
	pid_t pid = fork();
	if (pid == 0) {
		int fd = open("/dev/null", O_WRONLY);
		if (fd >= 0) {
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
			if (fd > STDERR_FILENO) close(fd);
		}
		alarm(5);
		execlp("sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	if (pid < 0) return 0;
	int status = 0;
	if (waitpid(pid, &status, 0) != pid) return 0;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int bp_capability_available(const bp_blueprint *bp, const char *name) {
	if (!bp || !name || !*name) return 0;
	for (size_t i = 0; i < bp->n_capabilities; i++)
		if (!strcmp(bp->capabilities[i].name, name))
			return bp->capabilities[i].available;
	return 0;
}

static const char *option_capability(const bp_field *f, const char *option) {
	for (size_t i = 0; i < f->n_option_reqs; i++)
		if (!strcmp(f->option_reqs[i].option, option))
			return f->option_reqs[i].capability;
	return NULL;
}

int bp_field_option_allowed(const bp_blueprint *bp, const bp_field *f, const char *option) {
	const char *cap = option_capability(f, option);
	if (!cap || !*cap) return 1;
	return bp_capability_available(bp, cap);
}

static void eval_capabilities(bp_blueprint *bp) {
	for (size_t i = 0; i < bp->n_capabilities; i++)
		bp->capabilities[i].available = probe_ok(bp->capabilities[i].probe);
}

static void filter_gated_options(bp_blueprint *bp) {
	for (size_t s = 0; s < bp->n_stages; s++) {
		for (size_t j = 0; j < bp->stages[s].n_fields; j++) {
			bp_field *f = &bp->stages[s].fields[j];
			if (!f->options || f->n_option_reqs == 0) continue;
			char *out = NULL;
			size_t len = 0;
			int first = 1;
			for (const char *p = f->options; p; ) {
				const char *nl = strchr(p, '\n');
				size_t n = nl ? (size_t)(nl - p) : strlen(p);
				char opt[256];
				if (n >= sizeof opt) n = sizeof opt - 1;
				memcpy(opt, p, n); opt[n] = '\0';
				if (bp_field_option_allowed(bp, f, opt)) {
					out = realloc(out, len + n + 2);
					if (!first) out[len++] = '\n';
					memcpy(out + len, opt, n);
					len += n;
					out[len] = '\0';
					first = 0;
				}
				p = nl ? nl + 1 : NULL;
			}
			free(f->options);
			f->options = out ? out : xdup("none");
			if (f->def && !bp_field_option_allowed(bp, f, f->def)) {
				const char *q = f->options;
				const char *nl = q ? strchr(q, '\n') : NULL;
				size_t n = q ? (nl ? (size_t)(nl - q) : strlen(q)) : 0;
				char *nd = malloc(n + 1);
				if (n) memcpy(nd, q, n);
				nd[n] = '\0';
				free(f->def);
				f->def = nd;
			}
		}
	}
}

static void cap_env_name(char *dst, size_t cap, const char *prefix, const char *name, int upper) {
	size_t n = strlen(prefix);
	if (n >= cap) n = cap - 1;
	memcpy(dst, prefix, n);
	dst[n] = '\0';
	for (const char *p = name; *p && n + 1 < cap; p++) {
		char c = *p;
		if (upper) c = (char)(c >= 'a' && c <= 'z' ? c - 32 : c);
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
			c = '_';
		dst[n++] = c;
	}
	dst[n] = '\0';
}

void bp_capability_env(const bp_blueprint *bp) {
	if (!bp) return;
	for (size_t i = 0; i < bp->n_capabilities; i++) {
		char key[160];
		const char *val = bp->capabilities[i].available ? "1" : "0";
		cap_env_name(key, sizeof key, "BP_CAP_", bp->capabilities[i].name, 1);
		setenv(key, val, 1);
		cap_env_name(key, sizeof key, "cap_", bp->capabilities[i].name, 0);
		setenv(key, val, 1);
	}
}

int bp_answers_check_capabilities(const bp_blueprint *bp, const bp_answers *a,
                                  char *err, size_t errsz) {
	if (!bp || !a) return 0;
	for (size_t s = 0; s < bp->n_stages; s++) {
		for (size_t j = 0; j < bp->stages[s].n_fields; j++) {
			const bp_field *f = &bp->stages[s].fields[j];
			if (!f->key || f->n_option_reqs == 0) continue;
			const char *v = bp_answers_get(a, f->key);
			if (!v || !*v) continue;
			if (!bp_field_option_allowed(bp, f, v)) {
				const char *cap = option_capability(f, v);
				snprintf(err, errsz,
				         "%s option \"%s\" needs capability \"%s\", which this device does not provide",
				         f->key, v, cap ? cap : "?");
				return -1;
			}
		}
	}
	return 0;
}

/* ---- load / free ---- */
bp_blueprint *bp_load(const char *path, char *errbuf, size_t errbufsz) {
	FILE *fp = fopen(path, "r");
	if (!fp) { snprintf(errbuf, errbufsz, "cannot open %s", path); return NULL; }
	char terr[200];
	toml_table_t *root = toml_parse_file(fp, terr, sizeof terr);
	fclose(fp);
	if (!root) { snprintf(errbuf, errbufsz, "parse %s: %s", path, terr); return NULL; }

	bp_blueprint *bp = calloc(1, sizeof *bp);
	toml_datum_t sd = toml_int_in(root, "schema");
	bp->schema = sd.ok ? (int)sd.u.i : 0;
	bp->kind   = tstr(root, "kind");
	bp->flavor = tstr(root, "flavor");
	bp->title  = tstr(root, "title");
	toml_table_t *arch = toml_table_in(root, "archive");
	if (arch) {
		bp->archive_url    = tstr(arch, "url");
		bp->archive_sha256 = tstr(arch, "sha256");
	}
	toml_table_t *cat = toml_table_in(root, "catalog");
	if (cat) bp->catalog_file = tstr(cat, "file");
	toml_table_t *caps = toml_table_in(root, "capabilities");
	if (caps) {
		int cn = 0;
		for (int i = 0; toml_key_in(caps, i); i++) cn++;
		bp->capabilities = calloc(cn > 0 ? cn : 1, sizeof(bp_capability));
		for (int i = 0; ; i++) {
			const char *k = toml_key_in(caps, i);
			if (!k) break;
			bp_capability *c = &bp->capabilities[bp->n_capabilities++];
			c->name = xdup(k);
			c->probe = tstr(caps, k);
		}
	}

	toml_array_t *stages = toml_array_in(root, "stage");
	if (stages) {
		int n = toml_array_nelem(stages);
		bp->stages = calloc(n > 0 ? n : 1, sizeof(bp_stage));
		for (int i = 0; i < n; i++) {
			toml_table_t *stab = toml_table_at(stages, i);
			if (!stab) continue;
			bp_stage *s = &bp->stages[bp->n_stages++];
			s->id          = tstr(stab, "id");
			s->title       = tstr(stab, "title");
			s->description = tstr(stab, "description");
			s->when        = tstr(stab, "when");
			toml_datum_t hd = toml_bool_in(stab, "hidden");
			s->hidden = hd.ok ? hd.u.b : 0;
			s->action        = tstr(stab, "action");
			s->action_script = tstr(stab, "action_script");
			if (!s->action_script) s->action_script = tstr(stab, "script"); /* declarative form */
			char *ph = tstr(stab, "phase");
			if (ph)
				s->phase = !strcmp(ph, "install") ? BP_PHASE_INSTALL : BP_PHASE_OOBE;
			else /* default from the blueprint's kind */
				s->phase = (bp->kind && !strcmp(bp->kind, "install")) ? BP_PHASE_INSTALL : BP_PHASE_OOBE;
			free(ph);

			toml_array_t *req = toml_array_in(stab, "requires");
			if (req) {
				int rn = toml_array_nelem(req);
				s->requires = calloc(rn > 0 ? rn : 1, sizeof(char *));
				for (int j = 0; j < rn; j++) {
					toml_datum_t rd = toml_string_at(req, j);
					if (rd.ok) s->requires[s->n_requires++] = rd.u.s;
				}
			}

			toml_array_t *fields = toml_array_in(stab, "field");
			if (fields) {
				int fn = toml_array_nelem(fields);
				s->fields = calloc(fn > 0 ? fn : 1, sizeof(bp_field));
				for (int j = 0; j < fn; j++) {
					toml_table_t *ft = toml_table_at(fields, j);
					if (!ft) continue;
					bp_field *f = &s->fields[s->n_fields++];
					f->key         = tstr(ft, "key");
					f->label       = tstr(ft, "label");
					f->def         = tstr(ft, "default");
					f->placeholder = tstr(ft, "placeholder");
					f->validate    = tstr(ft, "validate");
					f->when        = tstr(ft, "when");
					f->catalog     = tstr(ft, "catalog");
					char *ty = tstr(ft, "type");
					f->type = field_type(ty);
					free(ty);
					toml_datum_t rq = toml_bool_in(ft, "required");
					f->required = rq.ok ? rq.u.b : 0;
					toml_array_t *opts = toml_array_in(ft, "options");
					if (opts) f->options = join_opts(opts);
					toml_table_t *oreq = toml_table_in(ft, "option_requires");
					if (oreq) {
						int on = 0;
						for (int k = 0; toml_key_in(oreq, k); k++) on++;
						f->option_reqs = calloc(on > 0 ? on : 1, sizeof(bp_option_req));
						for (int k = 0; ; k++) {
							const char *ok = toml_key_in(oreq, k);
							if (!ok) break;
							bp_option_req *r = &f->option_reqs[f->n_option_reqs++];
							r->option = xdup(ok);
							r->capability = tstr(oreq, ok);
						}
					}
				}
			}
		}
	}
	eval_capabilities(bp);
	filter_gated_options(bp);
	toml_free(root);
	return bp;
}

void bp_free(bp_blueprint *bp) {
	if (!bp) return;
	for (size_t i = 0; i < bp->n_stages; i++) {
		bp_stage *s = &bp->stages[i];
		free(s->id); free(s->title); free(s->description); free(s->when);
		free(s->action); free(s->action_script);
		for (size_t j = 0; j < s->n_requires; j++) free(s->requires[j]);
		free(s->requires);
		for (size_t j = 0; j < s->n_fields; j++) {
			bp_field *f = &s->fields[j];
			free(f->key); free(f->label); free(f->options); free(f->def);
			free(f->placeholder); free(f->validate); free(f->when); free(f->catalog);
			for (size_t k = 0; k < f->n_option_reqs; k++) {
				free(f->option_reqs[k].option);
				free(f->option_reqs[k].capability);
			}
			free(f->option_reqs);
		}
		free(s->fields);
	}
	free(bp->stages); free(bp->kind); free(bp->flavor); free(bp->title);
	free(bp->archive_url); free(bp->archive_sha256);
	free(bp->catalog_file);
	bp_catalog_free(bp->catalog);
	for (size_t i = 0; i < bp->n_capabilities; i++) {
		free(bp->capabilities[i].name);
		free(bp->capabilities[i].probe);
	}
	free(bp->capabilities);
	free(bp);
}

/* ---- shared catalog ---- */
static char *join_space(toml_array_t *arr) {
	int n = toml_array_nelem(arr);
	size_t cap = 1, len = 0;
	char *out = malloc(cap);
	out[0] = '\0';
	for (int i = 0; i < n; i++) {
		toml_datum_t d = toml_string_at(arr, i);
		if (!d.ok) continue;
		size_t dl = strlen(d.u.s);
		out = realloc(out, len + dl + 2);
		if (len) out[len++] = ' ';
		memcpy(out + len, d.u.s, dl);
		len += dl;
		out[len] = '\0';
		free(d.u.s);
	}
	return out;
}

static void parse_pkg_table(toml_table_t *t, bp_flavor_packages **out, size_t *n) {
	if (!t) return;
	int count = 0;
	for (int i = 0; toml_key_in(t, i); i++) count++;
	if (count <= 0) return;
	*out = calloc((size_t)count, sizeof **out);
	for (int i = 0; ; i++) {
		const char *k = toml_key_in(t, i);
		if (!k) break;
		toml_array_t *arr = toml_array_in(t, k);
		if (!arr) continue;
		bp_flavor_packages *p = &(*out)[(*n)++];
		p->flavor = xdup(k);
		p->packages = join_space(arr);
	}
}

static void parse_value_table(toml_table_t *t, bp_flavor_value **out, size_t *n) {
	if (!t) return;
	int count = 0;
	for (int i = 0; toml_key_in(t, i); i++) count++;
	if (count <= 0) return;
	*out = calloc((size_t)count, sizeof **out);
	for (int i = 0; ; i++) {
		const char *k = toml_key_in(t, i);
		if (!k) break;
		char *v = tstr(t, k);
		if (!v) continue;
		bp_flavor_value *fv = &(*out)[(*n)++];
		fv->flavor = xdup(k);
		fv->value = v;
	}
}

static void parse_requires(toml_table_t *et, bp_catalog_entry *e) {
	toml_array_t *req = toml_array_in(et, "requires");
	if (!req) return;
	int rn = toml_array_nelem(req);
	e->requires = calloc(rn > 0 ? (size_t)rn : 1, sizeof(char *));
	for (int i = 0; i < rn; i++) {
		toml_datum_t d = toml_string_at(req, i);
		if (d.ok) e->requires[e->n_requires++] = d.u.s;
	}
}

static void catalog_entry_parse(toml_table_t *et, bp_catalog_entry *e) {
	e->id      = tstr(et, "id");
	e->label   = tstr(et, "label");
	e->session = tstr(et, "session");
	e->preview = tstr(et, "preview");
	toml_datum_t mb = toml_bool_in(et, "mobile");
	e->mobile = mb.ok ? mb.u.b : 0;
	parse_requires(et, e);
	parse_pkg_table(toml_table_in(et, "packages"), &e->packages, &e->n_packages);
	parse_pkg_table(toml_table_in(et, "native"), &e->native, &e->n_native);
	parse_pkg_table(toml_table_in(et, "fallback"), &e->fallback, &e->n_fallback);
	parse_value_table(toml_table_in(et, "service"), &e->service, &e->n_service);
	parse_value_table(toml_table_in(et, "binary"), &e->binary, &e->n_binary);
}

static void catalog_entry_free(bp_catalog_entry *e) {
	free(e->id); free(e->label); free(e->session); free(e->preview);
	for (size_t i = 0; i < e->n_requires; i++) free(e->requires[i]);
	free(e->requires);
	for (size_t i = 0; i < e->n_packages; i++) {
		free(e->packages[i].flavor); free(e->packages[i].packages);
	}
	free(e->packages);
	for (size_t i = 0; i < e->n_native; i++) {
		free(e->native[i].flavor); free(e->native[i].packages);
	}
	free(e->native);
	for (size_t i = 0; i < e->n_fallback; i++) {
		free(e->fallback[i].flavor); free(e->fallback[i].packages);
	}
	free(e->fallback);
	for (size_t i = 0; i < e->n_service; i++) {
		free(e->service[i].flavor); free(e->service[i].value);
	}
	free(e->service);
	for (size_t i = 0; i < e->n_binary; i++) {
		free(e->binary[i].flavor); free(e->binary[i].value);
	}
	free(e->binary);
}

bp_catalog *bp_catalog_load(const char *path, char *err, size_t errsz) {
	FILE *fp = fopen(path, "r");
	if (!fp) { snprintf(err, errsz, "cannot open %s", path); return NULL; }
	char terr[200];
	toml_table_t *root = toml_parse_file(fp, terr, sizeof terr);
	fclose(fp);
	if (!root) { snprintf(err, errsz, "parse %s: %s", path, terr); return NULL; }

	bp_catalog *c = calloc(1, sizeof *c);
	toml_datum_t sd = toml_int_in(root, "schema");
	c->schema = sd.ok ? (int)sd.u.i : 0;
	c->id = tstr(root, "id");
	toml_array_t *arr = toml_array_in(root, "desktop");
	if (arr) {
		int n = toml_array_nelem(arr);
		c->desktops = calloc(n > 0 ? (size_t)n : 1, sizeof *c->desktops);
		for (int i = 0; i < n; i++) {
			toml_table_t *et = toml_table_at(arr, i);
			if (!et) continue;
			catalog_entry_parse(et, &c->desktops[c->n_desktops++]);
		}
	}
	arr = toml_array_in(root, "login");
	if (arr) {
		int n = toml_array_nelem(arr);
		c->logins = calloc(n > 0 ? (size_t)n : 1, sizeof *c->logins);
		for (int i = 0; i < n; i++) {
			toml_table_t *et = toml_table_at(arr, i);
			if (!et) continue;
			catalog_entry_parse(et, &c->logins[c->n_logins++]);
		}
	}
	toml_free(root);

	if (c->schema != 1) {
		snprintf(err, errsz, "%s: unsupported catalog schema %d", path, c->schema);
		bp_catalog_free(c);
		return NULL;
	}
	return c;
}

void bp_catalog_free(bp_catalog *c) {
	if (!c) return;
	for (size_t i = 0; i < c->n_desktops; i++) catalog_entry_free(&c->desktops[i]);
	free(c->desktops);
	for (size_t i = 0; i < c->n_logins; i++) catalog_entry_free(&c->logins[i]);
	free(c->logins);
	free(c->id);
	free(c);
}

const bp_catalog_entry *bp_catalog_lookup(const bp_catalog *c, const char *kind,
                                          const char *label) {
	if (!c || !kind || !label) return NULL;
	const bp_catalog_entry *list = NULL;
	size_t n = 0;
	if (!strcmp(kind, "desktop")) { list = c->desktops; n = c->n_desktops; }
	else if (!strcmp(kind, "login")) { list = c->logins; n = c->n_logins; }
	else return NULL;
	for (size_t i = 0; i < n; i++)
		if (list[i].label && !strcmp(list[i].label, label)) return &list[i];
	return NULL;
}

/* Resolve a stored answer that may be a label ("KDE Plasma"), a stable id ("kde-plasma"), or a
 * helper session ("plasma"). The builder's legacy choices use the id/session spelling, while the
 * UI stores the label; accepting all three keeps --apply, the wizard, and the builder consistent. */
static const bp_catalog_entry *catalog_entry_for_answer(const bp_catalog *c, const char *kind,
                                                        const char *value) {
	if (!c || !kind || !value || !*value) return NULL;
	const bp_catalog_entry *list = NULL;
	size_t n = 0;
	if (!strcmp(kind, "desktop")) { list = c->desktops; n = c->n_desktops; }
	else if (!strcmp(kind, "login")) { list = c->logins; n = c->n_logins; }
	else return NULL;

	/* Exact label first (the normal UI path), then the stable id, then the helper session. */
	for (size_t i = 0; i < n; i++)
		if (list[i].label && !strcmp(list[i].label, value)) return &list[i];
	for (size_t i = 0; i < n; i++)
		if (list[i].id && !strcmp(list[i].id, value)) return &list[i];
	if (!strcmp(kind, "desktop"))
		for (size_t i = 0; i < n; i++)
			if (list[i].session && !strcmp(list[i].session, value)) return &list[i];
	/* Last: case-insensitive, so "kde plasma" / "KDE-PLASMA" also resolve. */
	for (size_t i = 0; i < n; i++) {
		if (list[i].label && !strcasecmp(list[i].label, value)) return &list[i];
		if (list[i].id && !strcasecmp(list[i].id, value)) return &list[i];
		if (!strcmp(kind, "desktop") && list[i].session &&
		    !strcasecmp(list[i].session, value)) return &list[i];
	}
	return NULL;
}

static const char *pkg_for_flavor(const bp_flavor_packages *list, size_t n, const char *flavor) {
	if (!flavor) return NULL;
	for (size_t i = 0; i < n; i++)
		if (list[i].flavor && !strcmp(list[i].flavor, flavor)) return list[i].packages;
	for (size_t i = 0; i < n; i++)
		if (list[i].flavor && !strcmp(list[i].flavor, "default")) return list[i].packages;
	return NULL;
}

static const char *value_for_flavor(const bp_flavor_value *list, size_t n, const char *flavor) {
	if (!flavor) return NULL;
	for (size_t i = 0; i < n; i++)
		if (list[i].flavor && !strcmp(list[i].flavor, flavor)) return list[i].value;
	for (size_t i = 0; i < n; i++)
		if (list[i].flavor && !strcmp(list[i].flavor, "default")) return list[i].value;
	return NULL;
}

int bp_catalog_entry_available(const bp_catalog_entry *e, const char *flavor) {
	if (!e) return 0;
	const char *p = pkg_for_flavor(e->packages, e->n_packages, flavor);
	if (p && *p) return 1;
	p = pkg_for_flavor(e->native, e->n_native, flavor);
	return p && *p;
}

int bp_catalog_local_path(const char *blueprint_dir, const char *file,
                          char *out, size_t outsz) {
	if (!file || !*file) return -1;
	if (file[0] == '/') {
		if (strlen(file) + 1 > outsz) return -1;
		snprintf(out, outsz, "%s", file);
		return 0;
	}
	int n = snprintf(out, outsz, "%s/../%s", blueprint_dir ? blueprint_dir : ".", file);
	return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

int bp_catalog_url(const char *base_url, const char *file, char *out, size_t outsz) {
	if (!base_url || !file || !*file) return -1;
	char base[768];
	snprintf(base, sizeof base, "%s", base_url);
	size_t len = strlen(base);
	while (len && base[len - 1] == '/') base[--len] = '\0';
	char *slash = strrchr(base, '/');
	char *scheme = strstr(base, "://");
	if (slash && slash > (scheme ? scheme + 2 : base)) *slash = '\0';
	int n = snprintf(out, outsz, "%s/%s", base, file);
	return (n > 0 && (size_t)n < outsz) ? 0 : -1;
}

static int options_has(const char *opts, const char *val) {
	if (!opts || !val) return 0;
	for (const char *p = opts; p; ) {
		const char *nl = strchr(p, '\n');
		size_t n = nl ? (size_t)(nl - p) : strlen(p);
		if (strlen(val) == n && !memcmp(p, val, n)) return 1;
		p = nl ? nl + 1 : NULL;
	}
	return 0;
}

static char *options_add(char *out, size_t *len, const char *opt) {
	size_t n = strlen(opt);
	out = realloc(out, *len + n + 2);
	if (*len) out[(*len)++] = '\n';
	memcpy(out + *len, opt, n);
	*len += n;
	out[*len] = '\0';
	return out;
}

int bp_bind_catalog(bp_blueprint *bp, const char *catalog_path, char *err, size_t errsz) {
	if (!bp) return -1;
	size_t bound = 0;
	for (size_t s = 0; s < bp->n_stages; s++)
		for (size_t j = 0; j < bp->stages[s].n_fields; j++)
			if (bp->stages[s].fields[j].catalog) bound++;
	if (!bound) return 0;
	if (!catalog_path || !*catalog_path) {
		snprintf(err, errsz, "blueprint binds the shared catalog but declares no [catalog] file");
		return -1;
	}

	bp_catalog *c = bp_catalog_load(catalog_path, err, errsz);
	if (!c) return -1;
	bp_catalog_free(bp->catalog);
	bp->catalog = c;

	for (size_t s = 0; s < bp->n_stages; s++) {
		for (size_t j = 0; j < bp->stages[s].n_fields; j++) {
			bp_field *f = &bp->stages[s].fields[j];
			if (!f->catalog) continue;
			const bp_catalog_entry *list = NULL;
			size_t n = 0;
			if (!strcmp(f->catalog, "desktop")) { list = c->desktops; n = c->n_desktops; }
			else if (!strcmp(f->catalog, "login")) { list = c->logins; n = c->n_logins; }
			else {
				snprintf(err, errsz, "field %s: unknown catalog section \"%s\"",
				         f->key ? f->key : "?", f->catalog);
				return -1;
			}

			char *opts = NULL;
			size_t olen = 0;
			opts = options_add(opts, &olen, "none");

			for (size_t k = 0; k < f->n_option_reqs; k++) {
				free(f->option_reqs[k].option);
				free(f->option_reqs[k].capability);
			}
			free(f->option_reqs);
			f->option_reqs = NULL;
			f->n_option_reqs = 0;

			for (size_t i = 0; i < n; i++) {
				const bp_catalog_entry *e = &list[i];
				if (!e->label || !*e->label) continue;
				if (!bp_catalog_entry_available(e, bp->flavor)) continue;
				/* Record every gate even when the option is unavailable. The UI hides it, but a
				 * stale answer or a direct --set must still be rejected by --apply. */
				for (size_t r = 0; r < e->n_requires; r++) {
					f->option_reqs = realloc(f->option_reqs,
					                         (f->n_option_reqs + 1) * sizeof *f->option_reqs);
					bp_option_req *or = &f->option_reqs[f->n_option_reqs++];
					or->option = xdup(e->label);
					or->capability = xdup(e->requires[r]);
				}
				int ok = 1;
				for (size_t r = 0; r < e->n_requires; r++)
					if (!bp_capability_available(bp, e->requires[r])) { ok = 0; break; }
				if (!ok) continue;
				opts = options_add(opts, &olen, e->label);
			}
			free(f->options);
			f->options = opts;
			if (f->def && !options_has(f->options, f->def)) {
				free(f->def);
				f->def = xdup("none");
			}
		}
	}
	return 0;
}

static void env_set(const char *key, const char *val) {
	setenv(key, val ? val : "", 1);
}

static void catalog_selection_desktop(const bp_blueprint *bp, const bp_answers *a,
                                      const bp_field *f) {
	const char *label = bp_answers_get(a, f->key);
	const bp_catalog_entry *e = NULL;
	if (label && *label && strcmp(label, "none"))
		e = catalog_entry_for_answer(bp->catalog, "desktop", label);
	const char *distro = e ? pkg_for_flavor(e->packages, e->n_packages, bp->flavor) : NULL;
	const char *native = e ? pkg_for_flavor(e->native, e->n_native, bp->flavor) : NULL;
	const char *fallback = e ? pkg_for_flavor(e->fallback, e->n_fallback, bp->flavor) : NULL;
	int has_d = distro && *distro, has_n = native && *native;

	env_set("BP_DESKTOP_ID", e ? e->id : "");
	env_set("BP_DESKTOP_LABEL", e ? e->label : "");
	env_set("BP_DESKTOP_SESSION", e ? e->session : "");
	env_set("BP_DESKTOP_MOBILE", e && e->mobile ? "1" : "0");
	env_set("BP_DESKTOP_PACKAGES", distro);
	env_set("BP_DESKTOP_NATIVE_PACKAGES", native);
	env_set("BP_DESKTOP_FALLBACK", fallback);
	env_set("BP_DESKTOP_PREVIEW", e ? e->preview : "");
	env_set("BP_DESKTOP_SOURCE",
	        !e ? "none" : (has_d && has_n) ? "both" : has_d ? "distro" : has_n ? "native" : "none");

	char reqs[512] = "";
	size_t len = 0;
	for (size_t r = 0; e && r < e->n_requires; r++) {
		size_t rl = strlen(e->requires[r]);
		if (len + rl + 2 >= sizeof reqs) break;
		if (len) reqs[len++] = ' ';
		memcpy(reqs + len, e->requires[r], rl);
		len += rl;
		reqs[len] = '\0';
	}
	env_set("BP_DESKTOP_REQUIRES", reqs);
}

static void catalog_selection_login(const bp_blueprint *bp, const bp_answers *a,
                                    const bp_field *f) {
	const char *label = bp_answers_get(a, f->key);
	const bp_catalog_entry *e = NULL;
	if (label && *label && strcmp(label, "none"))
		e = catalog_entry_for_answer(bp->catalog, "login", label);
	const char *distro = e ? pkg_for_flavor(e->packages, e->n_packages, bp->flavor) : NULL;
	const char *native = e ? pkg_for_flavor(e->native, e->n_native, bp->flavor) : NULL;
	int has_d = distro && *distro, has_n = native && *native;

	env_set("BP_DM_ID", e ? e->id : "");
	env_set("BP_DM_LABEL", e ? e->label : "");
	env_set("BP_DM_PACKAGES", distro);
	env_set("BP_DM_NATIVE_PACKAGES", native);
	env_set("BP_DM_SERVICE", e ? value_for_flavor(e->service, e->n_service, bp->flavor) : "");
	env_set("BP_DM_BINARY", e ? value_for_flavor(e->binary, e->n_binary, bp->flavor) : "");
	env_set("BP_DM_PREVIEW", e ? e->preview : "");
	env_set("BP_DM_SOURCE",
	        !e ? "none" : (has_d && has_n) ? "both" : has_d ? "distro" : has_n ? "native" : "none");
}

void bp_catalog_selection_env(const bp_blueprint *bp, const bp_answers *a) {
	if (!bp || !a) return;
	for (size_t s = 0; s < bp->n_stages; s++) {
		for (size_t j = 0; j < bp->stages[s].n_fields; j++) {
			const bp_field *f = &bp->stages[s].fields[j];
			if (!f->catalog || !f->key) continue;
			if (!strcmp(f->catalog, "desktop")) catalog_selection_desktop(bp, a, f);
			else if (!strcmp(f->catalog, "login")) catalog_selection_login(bp, a, f);
		}
	}
}

void bp_canonicalize_catalog_answers(const bp_blueprint *bp, bp_answers *a) {
	if (!bp || !a || !bp->catalog) return;
	for (size_t s = 0; s < bp->n_stages; s++) {
		for (size_t j = 0; j < bp->stages[s].n_fields; j++) {
			const bp_field *f = &bp->stages[s].fields[j];
			if (!f->catalog || !f->key) continue;
			const char *v = bp_answers_get(a, f->key);
			if (!v || !*v || !strcmp(v, "none")) continue;
			const bp_catalog_entry *e = catalog_entry_for_answer(bp->catalog, f->catalog, v);
			if (e && e->label && *e->label && strcmp(v, e->label))
				bp_answers_set(a, f->key, e->label);
		}
	}
}

/* ---- phase ordering (stable topo sort by `requires`) ---- */
size_t bp_phase_order(const bp_blueprint *bp, bp_phase phase, const bp_stage **out) {
	char emitted[256] = {0}; /* index-by-stage flag; blueprints are small */
	size_t count = 0;
	size_t want = 0;
	for (size_t i = 0; i < bp->n_stages; i++)
		if (bp->stages[i].phase == phase) want++;

	for (size_t pass = 0; pass < bp->n_stages + 1 && count < want; pass++) {
		int progress = 0;
		for (size_t i = 0; i < bp->n_stages && i < 256; i++) {
			const bp_stage *s = &bp->stages[i];
			if (s->phase != phase || emitted[i]) continue;
			int ready = 1;
			for (size_t r = 0; r < s->n_requires; r++) {
				/* required stage must be emitted already if it's in this phase */
				for (size_t k = 0; k < bp->n_stages && k < 256; k++) {
					if (bp->stages[k].id && s->requires[r] &&
					    !strcmp(bp->stages[k].id, s->requires[r]) &&
					    bp->stages[k].phase == phase && !emitted[k]) {
						ready = 0;
					}
				}
			}
			if (ready) { out[count++] = s; emitted[i] = 1; progress = 1; }
		}
		if (!progress) break; /* cycle / unsatisfiable — stop */
	}
	return count;
}

/* ---- answers store ---- */
static void ans_grow(bp_answers *a) {
	if (a->n + 1 > a->cap) { a->cap = a->cap ? a->cap * 2 : 8;
		a->keys = realloc(a->keys, a->cap * sizeof(char *));
		a->vals = realloc(a->vals, a->cap * sizeof(char *)); }
}
static void st_grow(bp_answers *a) {
	if (a->st_n + 1 > a->st_cap) { a->st_cap = a->st_cap ? a->st_cap * 2 : 8;
		a->st_ids  = realloc(a->st_ids,  a->st_cap * sizeof(char *));
		a->st_vals = realloc(a->st_vals, a->st_cap * sizeof(char *)); }
}

const char *bp_answers_get(const bp_answers *a, const char *key) {
	for (size_t i = 0; i < a->n; i++)
		if (!strcmp(a->keys[i], key)) return a->vals[i];
	return NULL;
}
void bp_answers_set(bp_answers *a, const char *key, const char *val) {
	for (size_t i = 0; i < a->n; i++)
		if (!strcmp(a->keys[i], key)) { free(a->vals[i]); a->vals[i] = xdup(val ? val : ""); return; }
	ans_grow(a);
	a->keys[a->n] = xdup(key);
	a->vals[a->n] = xdup(val ? val : "");
	a->n++;
}
const char *bp_stage_status(const bp_answers *a, const char *id) {
	for (size_t i = 0; i < a->st_n; i++)
		if (!strcmp(a->st_ids[i], id)) return a->st_vals[i];
	return NULL;
}
void bp_set_stage_status(bp_answers *a, const char *id, const char *status) {
	for (size_t i = 0; i < a->st_n; i++)
		if (!strcmp(a->st_ids[i], id)) { free(a->st_vals[i]); a->st_vals[i] = xdup(status); return; }
	st_grow(a);
	a->st_ids[a->st_n]  = xdup(id);
	a->st_vals[a->st_n] = xdup(status);
	a->st_n++;
}

bp_answers *bp_answers_load(const char *path) {
	bp_answers *a = calloc(1, sizeof *a);
	FILE *fp = fopen(path, "r");
	if (!fp) return a; /* empty store */
	char terr[200];
	toml_table_t *root = toml_parse_file(fp, terr, sizeof terr);
	fclose(fp);
	if (!root) return a;
	toml_table_t *meta = toml_table_in(root, "meta");
	if (meta) {
		a->flavor = tstr(meta, "flavor");
		toml_datum_t i1 = toml_bool_in(meta, "install_done"); a->install_done = i1.ok ? i1.u.b : 0;
		toml_datum_t i2 = toml_bool_in(meta, "oobe_done");    a->oobe_done    = i2.ok ? i2.u.b : 0;
	}
	toml_table_t *ans = toml_table_in(root, "answers");
	if (ans) {
		for (int i = 0; ; i++) {
			const char *k = toml_key_in(ans, i);
			if (!k) break;
			char *v = tstr(ans, k);
			if (v) { bp_answers_set(a, k, v); free(v); }
		}
	}
	toml_table_t *ss = toml_table_in(root, "stage_status");
	if (ss) {
		for (int i = 0; ; i++) {
			const char *k = toml_key_in(ss, i);
			if (!k) break;
			char *v = tstr(ss, k);
			if (v) { bp_set_stage_status(a, k, v); free(v); }
		}
	}
	toml_free(root);
	return a;
}

int bp_answers_save(const bp_answers *a, const char *path) {
	/* write atomically via <path>.tmp */
	char tmp[1024];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *fp = fopen(tmp, "w");
	if (!fp) return -1;
	fprintf(fp, "[meta]\nschema = 1\n");
	if (a->flavor) fprintf(fp, "flavor = \"%s\"\n", a->flavor);
	fprintf(fp, "install_done = %s\noobe_done = %s\n\n",
	        a->install_done ? "true" : "false", a->oobe_done ? "true" : "false");
	fprintf(fp, "[answers]\n");
	for (size_t i = 0; i < a->n; i++)
		fprintf(fp, "%s = \"%s\"\n", a->keys[i], a->vals[i]);
	fprintf(fp, "\n[stage_status]\n");
	for (size_t i = 0; i < a->st_n; i++)
		fprintf(fp, "%s = \"%s\"\n", a->st_ids[i], a->st_vals[i]);
	fclose(fp);
	return rename(tmp, path);
}

void bp_answers_free(bp_answers *a) {
	if (!a) return;
	for (size_t i = 0; i < a->n; i++) { free(a->keys[i]); free(a->vals[i]); }
	for (size_t i = 0; i < a->st_n; i++) { free(a->st_ids[i]); free(a->st_vals[i]); }
	free(a->keys); free(a->vals); free(a->st_ids); free(a->st_vals); free(a->flavor); free(a);
}

/* ---- ${key} templating ---- */
char *bp_expand(const char *s, const bp_answers *a) {
	if (!s) return xdup("");
	size_t cap = strlen(s) + 1, len = 0;
	char *out = malloc(cap);
	for (const char *p = s; *p; ) {
		if (p[0] == '$' && p[1] == '{') {
			const char *end = strchr(p + 2, '}');
			if (end) {
				char key[128];
				size_t kl = (size_t)(end - (p + 2));
				if (kl < sizeof key) {
					memcpy(key, p + 2, kl); key[kl] = '\0';
					const char *v = bp_answers_get(a, key);
					if (!v) v = "";
					size_t vl = strlen(v);
					out = realloc(out, len + vl + 1);
					memcpy(out + len, v, vl); len += vl;
					p = end + 1;
					continue;
				}
			}
		}
		out = realloc(out, len + 2);
		out[len++] = *p++;
	}
	out[len] = '\0';
	return out;
}

/* ---- `when` expression: key OP value joined by && / || ---- */
static void trim(char *s) {
	char *p = s; while (*p == ' ' || *p == '\t') p++;
	if (p != s) memmove(s, p, strlen(p) + 1);
	size_t n = strlen(s);
	while (n && (s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}
/* evaluate a single `key OP value` atom */
static int eval_atom(const char *atom, const bp_answers *a) {
	char buf[256];
	snprintf(buf, sizeof buf, "%s", atom);
	char *op = strstr(buf, "==");
	int neg = 0;
	if (!op) { op = strstr(buf, "!="); neg = 1; }
	if (!op) return 1; /* malformed → shown */
	char key[256], val[256];
	*op = '\0';
	snprintf(key, sizeof key, "%s", buf);
	snprintf(val, sizeof val, "%s", op + 2);
	trim(key); trim(val);
	/* strip surrounding quotes on val */
	size_t vl = strlen(val);
	if (vl >= 2 && (val[0] == '"' || val[0] == '\'') && val[vl-1] == val[0]) {
		val[vl-1] = '\0'; memmove(val, val + 1, strlen(val) + 1);
	}
	const char *cur = bp_answers_get(a, key);
	if (!cur) cur = "";
	int eq = !strcmp(cur, val);
	return neg ? !eq : eq;
}
int bp_when_eval(const char *expr, const bp_answers *a) {
	if (!expr || !*expr) return 1;
	char buf[512];
	snprintf(buf, sizeof buf, "%s", expr);
	/* OR of AND-terms */
	char *or_save = NULL;
	for (char *orterm = strtok_r(buf, "|", &or_save); orterm; orterm = strtok_r(NULL, "|", &or_save)) {
		if (!*orterm) continue; /* skip the empty token from "||" */
		char term[512];
		snprintf(term, sizeof term, "%s", orterm);
		int all = 1;
		char *and_save = NULL;
		int any = 0;
		for (char *at = strtok_r(term, "&", &and_save); at; at = strtok_r(NULL, "&", &and_save)) {
			if (!*at) continue;
			any = 1;
			if (!eval_atom(at, a)) { all = 0; break; }
		}
		if (any && all) return 1;
	}
	return 0;
}

/* ---- validation ---- */
int bp_validate(const char *regex, const char *val) {
	if (!regex || !*regex) return 1;
	regex_t re;
	if (regcomp(&re, regex, REG_EXTENDED | REG_NOSUB) != 0) return 1; /* bad regex → don't block */
	int ok = regexec(&re, val ? val : "", 0, NULL, 0) == 0;
	regfree(&re);
	return ok;
}

/* ---- action execution ---- */
static const char *PREAMBLE =
	"run_in_target(){ chroot \"$ROOT\" \"$@\"; }\n"
	"bp_log(){ echo \"LOG $*\"; }\n"
	"bp_progress(){ echo \"PROGRESS $1\"; }\n"
	"bp_fail(){ echo \"ERROR $*\"; exit 1; }\n";

int bp_run_stage_action(const bp_blueprint *bp, const bp_stage *st, const bp_answers *a,
                        const char *root, const char *scripts_dir,
                        char *const *secret_keys, char *const *secret_vals, size_t n_secrets,
                        int sink_fd) {
	if (!st->action && !st->action_script) return 0;

	/* assemble the script: preamble + (inline action | source the action_script) */
	char *body;
	if (st->action_script) {
		size_t need = strlen(scripts_dir ? scripts_dir : ".") + strlen(st->action_script) + 8;
		body = malloc(need);
		snprintf(body, need, ". '%s/%s'\n", scripts_dir ? scripts_dir : ".", st->action_script);
	} else {
		body = xdup(st->action);
	}
	size_t scriptlen = strlen(PREAMBLE) + strlen(body) + 1;
	char *script = malloc(scriptlen);
	snprintf(script, scriptlen, "%s%s", PREAMBLE, body);
	free(body);

	pid_t pid = fork();
	if (pid == 0) {
		if (sink_fd >= 0) { dup2(sink_fd, 1); dup2(sink_fd, 2); }
		setenv("ROOT", root ? root : "/", 1);
		for (size_t i = 0; i < a->n; i++) {
			char env[160];
			snprintf(env, sizeof env, "ANS_%s", a->keys[i]);
			setenv(env, a->vals[i], 1);
		}
		for (size_t i = 0; i < n_secrets; i++) {
			char env[160];
			snprintf(env, sizeof env, "ANS_%s", secret_keys[i]);
			setenv(env, secret_vals[i], 1);
		}
		bp_catalog_selection_env(bp, a);
		execlp("sh", "sh", "-c", script, (char *)NULL);
		_exit(127);
	}
	free(script);
	if (pid < 0) return -1;
	int status = 0;
	waitpid(pid, &status, 0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

/* ---- fetch + verify (curl/wget; feather not involved) ---- */
/* PRP boots without a real clock (no writable RTC), and TLS rejects the mirror's certificate as
 * "not yet valid" at 1970. Run the shared NTP helper before the first HTTPS fetch. The script owns
 * the feature flag, server list and timeouts, and is cheap when the clock is already valid. */
void bp_clock_sync(void) {
	if (time(NULL) >= (time_t)1704067200) return; /* 2024-01-01 UTC */
	pid_t pid = fork();
	if (pid == 0) {
		execlp("sh", "sh", "-c", "prp-ntp sync >/dev/null 2>&1", (char *)NULL);
		_exit(127);
	}
	if (pid > 0) {
		int st;
		waitpid(pid, &st, 0);
	}
}

static int fetch_url(const char *url, const char *out) {
	pid_t pid = fork();
	if (pid == 0) {
		execlp("curl", "curl", "-fsSL", "--retry", "2", "--connect-timeout", "5", "--max-time", "20",
		       "-o", out, url, (char *)NULL);
		execlp("wget", "wget", "-q", "-T", "10", "-O", out, url, (char *)NULL);
		_exit(127);
	}
	if (pid < 0) return -1;
	int st = 0;
	waitpid(pid, &st, 0);
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

int bp_fetch_verify(const char *url, const char *pubkey_path, const char *out_path,
                    char *err, size_t errsz) {
	bp_clock_sync();
	char sigurl[1024], sigout[1024];
	snprintf(sigurl, sizeof sigurl, "%s.sig", url);
	snprintf(sigout, sizeof sigout, "%s.sig", out_path);
	if (fetch_url(url, out_path) != 0) { snprintf(err, errsz, "fetch failed: %s", url); return -1; }
	if (fetch_url(sigurl, sigout) != 0) { snprintf(err, errsz, "fetch failed: %s", sigurl); return -1; }
	if (bp_verify_file(out_path, sigout, pubkey_path, err, errsz) != 0) {
		remove(out_path); /* never leave an unverified blueprint on disk */
		return -1;
	}
	return 0;
}

int bp_fetch_flavors(const char *base_url, const char *pubkey_path, char *out, size_t outcap,
                     char *err, size_t errsz) {
	char url[600];
	snprintf(url, sizeof url, "%s/index.toml", base_url);
	if (bp_fetch_verify(url, pubkey_path, "/tmp/prp-bp-index.toml", err, errsz) != 0) return -1;
	FILE *fp = fopen("/tmp/prp-bp-index.toml", "r");
	if (!fp) { snprintf(err, errsz, "no index"); return -1; }
	char terr[200];
	toml_table_t *root = toml_parse_file(fp, terr, sizeof terr);
	fclose(fp);
	if (!root) { snprintf(err, errsz, "parse index: %s", terr); return -1; }
	toml_array_t *arr = toml_array_in(root, "flavor");
	out[0] = '\0';
	size_t len = 0;
	int count = 0;
	if (arr) {
		int n = toml_array_nelem(arr);
		for (int i = 0; i < n; i++) {
			toml_table_t *t = toml_table_at(arr, i);
			if (!t) continue;
			/* `id` is the canonical directory/URL name. `name` is display text
			 * ("Alpine") and must never reach a path: the mirror is
			 * case-sensitive, so /blueprints/edge/Alpine 404s. Older indexes may
			 * omit `id`; slug the display name the same way prp-flavor does
			 * (tr 'A-Z ' 'a-z-'). */
			char *id = tstr(t, "id");
			if (!id) {
				id = tstr(t, "name");
				if (!id) continue;
				for (char *p = id; *p; p++) {
					if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
					else if (*p == ' ') *p = '-';
				}
			}
			size_t nl = strlen(id);
			if (len + nl + 2 < outcap) {
				if (len) out[len++] = '\n';
				memcpy(out + len, id, nl);
				len += nl;
				out[len] = '\0';
				count++;
			}
			free(id);
		}
	}
	toml_free(root);
	if (count == 0) { snprintf(err, errsz, "index lists no flavors"); return -1; }
	return count;
}

int bp_fetch_flavors_file(const char *base_url, const char *pubkey_path, const char *out_path) {
	if (!base_url || !pubkey_path || !out_path) return -1;
	char list[4096], err[512];
	list[0] = '\0';
	err[0] = '\0';
	int n = bp_fetch_flavors(base_url, pubkey_path, list, sizeof list, err, sizeof err);
	FILE *fp = fopen(out_path, "w");
	if (!fp) return -1;
	if (n > 0) {
		fprintf(fp, "OK\n%s\n", list);
	} else {
		fprintf(fp, "ERR\n%s\n", err[0] ? err : "fetch failed");
	}
	if (fclose(fp) != 0) return -1;
	return n > 0 ? 0 : -1;
}

pid_t bp_fetch_flavors_async(const char *base_url, const char *pubkey_path, const char *out_path) {
	if (!base_url || !*base_url || !pubkey_path || !out_path) return -1;
	unlink(out_path);
	char *const argv[] = {
		(char *)"prp-gui", (char *)"--fetch-flavors",
		(char *)base_url, (char *)pubkey_path, (char *)out_path, NULL
	};
	pid_t pid = fork();
	if (pid == 0) {
		execve("/proc/self/exe", argv, environ);
		_exit(127);
	}
	return pid;
}

int bp_fetch_flavors_read(const char *out_path, char *out, size_t outcap, char *err, size_t errsz) {
	if (out && outcap) out[0] = '\0';
	if (err && errsz) err[0] = '\0';
	FILE *fp = out_path ? fopen(out_path, "r") : NULL;
	if (!fp) {
		if (err && errsz) snprintf(err, errsz, "fetch helper produced no result");
		return -1;
	}
	char head[16];
	if (!fgets(head, sizeof head, fp)) {
		fclose(fp);
		if (err && errsz) snprintf(err, errsz, "fetch helper wrote no result");
		return -1;
	}
	if (strncmp(head, "OK", 2) == 0) {
		size_t len = 0;
		int count = 0;
		char line[512];
		while (fgets(line, sizeof line, fp)) {
			size_t n = strlen(line);
			while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
			if (!n) continue;
			if (out && outcap > 0 && len + n + 2 < outcap) {
				if (len) out[len++] = '\n';
				memcpy(out + len, line, n);
				len += n;
				out[len] = '\0';
				count++;
			}
		}
		fclose(fp);
		if (count == 0) {
			if (err && errsz) snprintf(err, errsz, "index lists no flavors");
			return -1;
		}
		return count;
	}
	if (strncmp(head, "ERR", 3) == 0) {
		size_t el = 0;
		char line[256];
		while (fgets(line, sizeof line, fp)) {
			size_t n = strlen(line);
			while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
			if (!n) continue;
			if (err && errsz > 0 && el + n + 2 < errsz) {
				if (el) err[el++] = ' ';
				memcpy(err + el, line, n);
				el += n;
				err[el] = '\0';
			}
		}
		fclose(fp);
		if (err && errsz && !err[0]) snprintf(err, errsz, "fetch failed");
		return -1;
	}
	fclose(fp);
	if (err && errsz) snprintf(err, errsz, "fetch helper wrote an unknown result");
	return -1;
}
