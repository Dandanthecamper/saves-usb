/* saves-usb: back up / restore PS5 game saves to a USB drive, with a control page.
 * Raw copy of /user/home/<id>/savedata_prospero (PS5) and savedata (PS4).
 * Saves stay encrypted: a restore works on the same console and account only.
 * Page and API on port 9124. License: GPL-3.0. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef HOST_TEST
typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);
static void toast(const char* m) {
  notify_request_t r;
  memset(&r, 0, sizeof(r));
  snprintf(r.message, sizeof(r.message), "%s", m);
  sceKernelSendNotificationRequest(0, &r, sizeof(r), 0);
}
#else
static void toast(const char* m) { fprintf(stderr, "TOAST: %s\n", m); }
#endif

#define EMBED(sym, file) \
  __asm__(".section .rodata\n.global " #sym "_start\n" #sym "_start:\n.incbin \"" file "\"\n" \
          ".global " #sym "_end\n" #sym "_end:\n.byte 0\n.previous\n"); \
  extern const unsigned char sym##_start[]; \
  extern const unsigned char sym##_end[];
EMBED(page, "page.html")

#define PORT_DEFAULT 9124
#define BKDIR "saves-usb"
#define SAFETY_SUFFIX "_securite"
#define BUFSZ (1024 * 1024)

static const char* HOME_ROOT = "/user/home";
static const char* SUBS[] = {"savedata_prospero", "savedata"};
#define NSUBS 2

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
  int running;
  char op[16];
  uint64_t done, total;
  int finished; /* a result is available */
  int ok;
  char msg[256];
} job;

/* ---------- helpers ---------- */
static int name_ok(const char* n) {
  size_t i, l = strlen(n);
  if (l == 0 || l > 64) return 0;
  for (i = 0; i < l; i++) {
    char c = n[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-')) return 0;
  }
  return 1;
}

static int is_dir(const char* p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* find a writable USB root; returns 1 if found */
static int usb_root(char* out, size_t n) {
  const char* env = getenv("SAVES_USB");
  char p[64];
  int i;
  if (env) {
    if (is_dir(env) && access(env, W_OK) == 0) { snprintf(out, n, "%s", env); return 1; }
    return 0;
  }
  for (i = 0; i < 8; i++) {
    snprintf(p, sizeof(p), "/mnt/usb%d", i);
    if (is_dir(p) && access(p, W_OK) == 0) { snprintf(out, n, "%s", p); return 1; }
  }
  return 0;
}

static int mkdir_p(const char* path) {
  char tmp[1024];
  size_t i, l = strlen(path);
  if (l >= sizeof(tmp)) return -1;
  memcpy(tmp, path, l + 1);
  for (i = 1; i < l; i++) {
    if (tmp[i] == '/') {
      tmp[i] = 0;
      if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
      tmp[i] = '/';
    }
  }
  if (mkdir(tmp, 0777) != 0 && errno != EEXIST) return -1;
  return 0;
}

static void measure(const char* path, uint64_t* bytes, uint64_t* files) {
  DIR* d = opendir(path);
  struct dirent* e;
  if (!d) return;
  while ((e = readdir(d))) {
    char p[1024];
    struct stat st;
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (snprintf(p, sizeof(p), "%s/%s", path, e->d_name) >= (int)sizeof(p)) continue;
    if (lstat(p, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) measure(p, bytes, files);
    else if (S_ISREG(st.st_mode)) { *bytes += (uint64_t)st.st_size; (*files)++; }
  }
  closedir(d);
}

static void progress_add(uint64_t n) {
  pthread_mutex_lock(&mu);
  job.done += n;
  pthread_mutex_unlock(&mu);
}

static int copy_file(const char* src, const char* dst, char* buf) {
  int in = open(src, O_RDONLY), out;
  ssize_t r;
  if (in < 0) return -1;
  out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out < 0) { close(in); return -2; }
  while ((r = read(in, buf, BUFSZ)) > 0) {
    ssize_t off = 0;
    while (off < r) {
      ssize_t w = write(out, buf + off, (size_t)(r - off));
      if (w <= 0) { close(in); close(out); return -3; }
      off += w;
    }
    progress_add((uint64_t)r);
  }
  if (r < 0) { close(in); close(out); return -4; }
  fsync(out);
  close(in);
  if (close(out) != 0) return -5;
#ifdef HOST_TEST
  {
    const char* d = getenv("SAVES_DELAY_US");
    if (d) usleep((useconds_t)atoi(d));
  }
#endif
  return 0;
}

static int copy_tree(const char* src, const char* dst, char* buf, int* errs) {
  DIR* d = opendir(src);
  struct dirent* e;
  if (!d) return -1;
  if (mkdir_p(dst) != 0) { closedir(d); return -2; }
  while ((e = readdir(d))) {
    char s[1024], t[1024];
    struct stat st;
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    if (snprintf(s, sizeof(s), "%s/%s", src, e->d_name) >= (int)sizeof(s)) { (*errs)++; continue; }
    if (snprintf(t, sizeof(t), "%s/%s", dst, e->d_name) >= (int)sizeof(t)) { (*errs)++; continue; }
    if (lstat(s, &st) != 0) { (*errs)++; continue; }
    if (S_ISDIR(st.st_mode)) {
      if (copy_tree(s, t, buf, errs) != 0) (*errs)++;
    } else if (S_ISREG(st.st_mode)) {
      if (copy_file(s, t, buf) != 0) (*errs)++;
    }
  }
  closedir(d);
  return 0;
}

static int count_titles(const char* base) {
  DIR* d = opendir(base);
  struct dirent* e;
  int n = 0;
  if (!d) return 0;
  while ((e = readdir(d))) {
    char p[1024];
    if (e->d_name[0] == '.') continue;
    snprintf(p, sizeof(p), "%s/%s", base, e->d_name);
    if (is_dir(p)) n++;
  }
  closedir(d);
  return n;
}

static int count_games_in(const char* root /* home or backup dir */) {
  DIR* d = opendir(root);
  struct dirent* e;
  int n = 0, i;
  if (!d) return 0;
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    for (i = 0; i < NSUBS; i++) {
      char p[1024];
      snprintf(p, sizeof(p), "%s/%s/%s", root, e->d_name, SUBS[i]);
      n += count_titles(p);
    }
  }
  closedir(d);
  return n;
}

static void set_result(int ok, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void set_result(int ok, const char* fmt, ...) {
  va_list ap;
  pthread_mutex_lock(&mu);
  va_start(ap, fmt);
  vsnprintf(job.msg, sizeof(job.msg), fmt, ap);
  va_end(ap);
  job.ok = ok;
  job.finished = 1;
  job.running = 0;
  pthread_mutex_unlock(&mu);
}

/* ---------- operations ---------- */
static int newest_safety(const char* bk, char* out, size_t n) {
  DIR* d = opendir(bk);
  struct dirent* e;
  char best[128] = "";
  size_t sl = strlen(SAFETY_SUFFIX);
  if (!d) return 0;
  while ((e = readdir(d))) {
    size_t l = strlen(e->d_name);
    if (l > sl && !strcmp(e->d_name + l - sl, SAFETY_SUFFIX) && strcmp(e->d_name, best) > 0)
      snprintf(best, sizeof(best), "%s", e->d_name);
  }
  closedir(d);
  if (!best[0]) return 0;
  snprintf(out, n, "%s", best);
  return 1;
}

/* copy all saves into <usb>/saves-usb/<name>; returns 0 on success */
static int backup_all(const char* usb, const char* suffix, char* outname, size_t on, int* games, int* errs) {
  char bk[1024], part[1024], fin[1024], nm[128];
  char* buf;
  time_t t = time(NULL);
  struct tm tmv;
  DIR* d;
  struct dirent* e;
  uint64_t bytes = 0, files = 0;
  struct statvfs sv;
  int i;

  localtime_r(&t, &tmv);
  strftime(nm, sizeof(nm), "%Y-%m-%d_%H%M%S", &tmv);
  if (suffix[0]) strncat(nm, suffix, sizeof(nm) - strlen(nm) - 1);
  snprintf(bk, sizeof(bk), "%s/%s", usb, BKDIR);
  snprintf(part, sizeof(part), "%s/%s.partial", bk, nm);
  snprintf(fin, sizeof(fin), "%s/%s", bk, nm);
  if (is_dir(fin)) return -10;

  *games = count_games_in(HOME_ROOT);
  d = opendir(HOME_ROOT);
  if (!d) return -11;
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    for (i = 0; i < NSUBS; i++) {
      char p[1024];
      snprintf(p, sizeof(p), "%s/%s/%s", HOME_ROOT, e->d_name, SUBS[i]);
      if (is_dir(p)) measure(p, &bytes, &files);
    }
  }
  closedir(d);
  if (files == 0) return -12;
  if (statvfs(usb, &sv) == 0 && (uint64_t)sv.f_bavail * sv.f_frsize < bytes + (16u << 20)) return -13;

  pthread_mutex_lock(&mu);
  job.total = bytes;
  job.done = 0;
  pthread_mutex_unlock(&mu);
  if (mkdir_p(part) != 0) return -14;
  buf = malloc(BUFSZ);
  if (!buf) return -15;
  d = opendir(HOME_ROOT);
  if (!d) { free(buf); return -11; }
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    for (i = 0; i < NSUBS; i++) {
      char s[1024], t2[1024];
      snprintf(s, sizeof(s), "%s/%s/%s", HOME_ROOT, e->d_name, SUBS[i]);
      if (!is_dir(s)) continue;
      snprintf(t2, sizeof(t2), "%s/%s/%s", part, e->d_name, SUBS[i]);
      copy_tree(s, t2, buf, errs);
    }
  }
  closedir(d);
  free(buf);
  if (*errs > 0) return -16; /* keep .partial for inspection, never promote it */
  if (rename(part, fin) != 0) return -17;
  snprintf(outname, on, "%s", nm);
  return 0;
}

static const char* bk_err(int c) {
  switch (c) {
    case -10: return "Dossier de sauvegarde deja existant";
    case -11: return "Impossible de lire les saves de la PS5";
    case -12: return "Aucune sauvegarde de jeu trouvee";
    case -13: return "Pas assez de place sur la cle USB";
    case -14: return "Impossible d'ecrire sur la cle USB";
    case -15: return "Memoire insuffisante";
    case -16: return "Erreurs de copie, sauvegarde non validee";
    case -17: return "Impossible de finaliser la sauvegarde";
    default: return "Erreur inconnue";
  }
}

static void* job_save(void* arg) {
  char usb[512], nm[128];
  int games = 0, errs = 0, rc;
  (void)arg;
  if (!usb_root(usb, sizeof(usb))) { set_result(0, "Aucune cle USB detectee"); toast("Saves USB : aucune cle USB detectee"); return NULL; }
  rc = backup_all(usb, "", nm, sizeof(nm), &games, &errs);
  if (rc != 0) {
    set_result(0, "%s", bk_err(rc));
    toast("Saves USB : echec de la sauvegarde");
  } else {
    set_result(1, "Sauvegarde terminee : %d jeux, dossier %s.", games, nm);
    toast("Saves USB : sauvegarde terminee");
  }
  return NULL;
}

/* restore from <usb>/saves-usb/<name>; safety=1 makes a snapshot of current saves first */
static int restore_from(const char* usb, const char* name, int safety, int* restored, int* skipped, int* errs) {
  char dir[1024], bn[128];
  char* buf;
  DIR* d;
  struct dirent* e;
  uint64_t bytes = 0, files = 0;
  int i, g = 0, e2 = 0, rc;

  snprintf(dir, sizeof(dir), "%s/%s/%s", usb, BKDIR, name);
  if (!is_dir(dir)) return -20;
  if (safety) {
    pthread_mutex_lock(&mu);
    snprintf(job.op, sizeof(job.op), "safety");
    pthread_mutex_unlock(&mu);
    rc = backup_all(usb, SAFETY_SUFFIX, bn, sizeof(bn), &g, &e2);
    if (rc != 0) return -21;
  }
  d = opendir(dir);
  if (!d) return -22;
  while ((e = readdir(d))) {
    char hu[1024];
    if (e->d_name[0] == '.') continue;
    snprintf(hu, sizeof(hu), "%s/%s", HOME_ROOT, e->d_name);
    if (!is_dir(hu)) continue;
    for (i = 0; i < NSUBS; i++) {
      char s[1024];
      snprintf(s, sizeof(s), "%s/%s/%s", dir, e->d_name, SUBS[i]);
      if (is_dir(s)) measure(s, &bytes, &files);
    }
  }
  closedir(d);
  if (files == 0) return -23;
  pthread_mutex_lock(&mu);
  snprintf(job.op, sizeof(job.op), "restore");
  job.total = bytes;
  job.done = 0;
  pthread_mutex_unlock(&mu);
  buf = malloc(BUFSZ);
  if (!buf) return -24;
  d = opendir(dir);
  if (!d) { free(buf); return -22; }
  while ((e = readdir(d))) {
    char hu[1024];
    if (e->d_name[0] == '.') continue;
    snprintf(hu, sizeof(hu), "%s/%s", HOME_ROOT, e->d_name);
    if (!is_dir(hu)) { (*skipped)++; continue; } /* account not on this console */
    for (i = 0; i < NSUBS; i++) {
      char s[1024], t[1024];
      snprintf(s, sizeof(s), "%s/%s/%s", dir, e->d_name, SUBS[i]);
      if (!is_dir(s)) continue;
      snprintf(t, sizeof(t), "%s/%s", hu, SUBS[i]);
      *restored += count_titles(s);
      copy_tree(s, t, buf, errs);
    }
  }
  closedir(d);
  free(buf);
  return *errs > 0 ? -25 : 0;
}

static const char* rs_err(int c) {
  switch (c) {
    case -20: return "Sauvegarde introuvable sur la cle";
    case -21: return "Instantane de securite impossible, restauration annulee";
    case -22: return "Impossible de lire la sauvegarde";
    case -23: return "Rien a restaurer pour les comptes de cette console";
    case -24: return "Memoire insuffisante";
    case -25: return "Erreurs pendant la restauration, reessaie ou annule";
    default: return "Erreur inconnue";
  }
}

static char arg_name[128];
static int arg_safety;

static void* job_restore(void* arg) {
  char usb[512];
  int restored = 0, skipped = 0, errs = 0, rc;
  (void)arg;
  if (!usb_root(usb, sizeof(usb))) { set_result(0, "Aucune cle USB detectee"); toast("Saves USB : aucune cle USB detectee"); return NULL; }
  rc = restore_from(usb, arg_name, arg_safety, &restored, &skipped, &errs);
  if (rc != 0) {
    set_result(0, "%s", rs_err(rc));
    toast("Saves USB : echec de la restauration");
  } else if (arg_safety) {
    set_result(1, "Restauration terminee depuis %s (%d jeux). Instantane de securite garde sur la cle.%s", arg_name, restored, skipped ? " Un compte absent de cette console a ete ignore." : "");
    toast("Saves USB : restauration terminee");
  } else {
    set_result(1, "Restauration annulee : tes saves d'avant sont revenues (%d jeux).", restored);
    toast("Saves USB : restauration annulee");
  }
  return NULL;
}

static int start_job(const char* op, void* (*fn)(void*)) {
  pthread_t th;
  pthread_mutex_lock(&mu);
  if (job.running) { pthread_mutex_unlock(&mu); return -1; }
  job.running = 1;
  job.finished = 0;
  job.ok = 0;
  job.done = job.total = 0;
  job.msg[0] = 0;
  snprintf(job.op, sizeof(job.op), "%s", op);
  pthread_mutex_unlock(&mu);
  if (pthread_create(&th, NULL, fn, NULL) != 0) {
    pthread_mutex_lock(&mu);
    job.running = 0;
    pthread_mutex_unlock(&mu);
    return -2;
  }
  pthread_detach(th);
  return 0;
}

/* ---------- HTTP ---------- */
static int cmp_desc(const void* a, const void* b) { return strcmp((const char*)b, (const char*)a); }

static int build_status(char* out, size_t n) {
  char usb[512];
  int have = usb_root(usb, sizeof(usb));
  unsigned long long free_mb = 0;
  char names[64][96];
  int cnt = 0, i;
  size_t o = 0;
  struct statvfs sv;
  char op[16], msg[256];
  int running, finished, ok;
  uint64_t done, total;

  if (have && statvfs(usb, &sv) == 0) free_mb = ((unsigned long long)sv.f_bavail * sv.f_frsize) >> 20;
  if (have) {
    char bk[1024];
    DIR* d;
    struct dirent* e;
    snprintf(bk, sizeof(bk), "%s/%s", usb, BKDIR);
    d = opendir(bk);
    if (d) {
      while ((e = readdir(d)) && cnt < 64) {
        size_t l = strlen(e->d_name);
        if (e->d_name[0] == '.' || l >= 96 || !name_ok(e->d_name)) continue;
        if (l > 8 && !strcmp(e->d_name + l - 8, ".partial")) continue;
        snprintf(names[cnt++], 96, "%s", e->d_name);
      }
      closedir(d);
    }
    qsort(names, (size_t)cnt, 96, cmp_desc);
  }
  pthread_mutex_lock(&mu);
  running = job.running; finished = job.finished; ok = job.ok;
  done = job.done; total = job.total;
  snprintf(op, sizeof(op), "%s", job.op);
  snprintf(msg, sizeof(msg), "%s", job.msg);
  pthread_mutex_unlock(&mu);
  /* msg never contains a double quote or backslash (fixed strings and name_ok names) */
  o += (size_t)snprintf(out + o, n - o,
    "{\"usb\":%s,\"free_mb\":%llu,\"games\":%d,\"running\":%s,\"op\":\"%s\",\"done\":%llu,\"total\":%llu,"
    "\"finished\":%s,\"ok\":%s,\"msg\":\"%s\",\"backups\":[",
    have ? "true" : "false", free_mb, count_games_in(HOME_ROOT), running ? "true" : "false", op,
    (unsigned long long)done, (unsigned long long)total, finished ? "true" : "false", ok ? "true" : "false", msg);
  for (i = 0; i < cnt && o + 200 < n; i++) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s/%s", usb, BKDIR, names[i]);
    o += (size_t)snprintf(out + o, n - o, "%s{\"name\":\"%s\",\"games\":%d}", i ? "," : "", names[i], count_games_in(p));
  }
  o += (size_t)snprintf(out + o, n - o, "]}");
  return (int)o;
}

static void send_all(int c, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = write(c, p, n);
    if (w <= 0) return;
    p += w; n -= (size_t)w;
  }
}

static void reply(int c, int code, const char* ctype, const char* body, size_t n) {
  char h[256];
  const char* st = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" : "Error";
  int l = snprintf(h, sizeof(h), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", code, st, ctype, n);
  send_all(c, h, (size_t)l);
  send_all(c, body, n);
}

static void reply_json(int c, int code, const char* s) { reply(c, code, "application/json", s, strlen(s)); }

static void handle(int c) {
  char req[4096], path[256] = "", query[256] = "", method[8] = "";
  ssize_t r = read(c, req, sizeof(req) - 1);
  char *q, *sp;
  int has_hdr;
  if (r <= 0) return;
  req[r] = 0;
  if (sscanf(req, "%7s %255s", method, path) != 2) { reply_json(c, 400, "{\"error\":\"bad request\"}"); return; }
  if ((q = strchr(path, '?'))) { *q = 0; snprintf(query, sizeof(query), "%s", q + 1); }
  has_hdr = strcasestr(req, "\r\nX-Saves: 1") != NULL;
  (void)sp;
  if (!strcmp(method, "GET") && !strcmp(path, "/")) {
    reply(c, 200, "text/html; charset=utf-8", (const char*)page_start, (size_t)(page_end - page_start));
  } else if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
    static char out[16384];
    int n = build_status(out, sizeof(out));
    reply(c, 200, "application/json", out, (size_t)n);
  } else if (!strcmp(method, "POST")) {
    int rc = 0;
    if (!has_hdr) { reply_json(c, 403, "{\"error\":\"missing header\"}"); return; }
    if (!strcmp(path, "/api/save")) {
      rc = start_job("save", job_save);
    } else if (!strcmp(path, "/api/restore")) {
      char nm[128] = "";
      char* p = strstr(query, "name=");
      if (p) { p += 5; size_t i = 0; while (p[i] && p[i] != '&' && i < 100) { nm[i] = p[i]; i++; } nm[i] = 0; }
      if (!name_ok(nm)) { reply_json(c, 400, "{\"error\":\"bad name\"}"); return; }
      pthread_mutex_lock(&mu);
      int busy = job.running;
      pthread_mutex_unlock(&mu);
      if (busy) { reply_json(c, 409, "{\"error\":\"busy\"}"); return; }
      snprintf(arg_name, sizeof(arg_name), "%s", nm);
      arg_safety = 1;
      rc = start_job("restore", job_restore);
    } else if (!strcmp(path, "/api/undo")) {
      char usb[512], nm[128];
      pthread_mutex_lock(&mu);
      int busy = job.running;
      pthread_mutex_unlock(&mu);
      if (busy) { reply_json(c, 409, "{\"error\":\"busy\"}"); return; }
      char bk[1024];
      if (!usb_root(usb, sizeof(usb))) { reply_json(c, 400, "{\"error\":\"no usb\"}"); return; }
      snprintf(bk, sizeof(bk), "%s/%s", usb, BKDIR);
      if (!newest_safety(bk, nm, sizeof(nm))) { reply_json(c, 400, "{\"error\":\"no safety snapshot\"}"); return; }
      snprintf(arg_name, sizeof(arg_name), "%s", nm);
      arg_safety = 0;
      rc = start_job("undo", job_restore);
    } else {
      reply_json(c, 404, "{\"error\":\"not found\"}");
      return;
    }
    if (rc == -1) reply_json(c, 409, "{\"error\":\"busy\"}");
    else if (rc != 0) reply_json(c, 500, "{\"error\":\"cannot start\"}");
    else reply_json(c, 200, "{\"started\":true}");
  } else {
    reply_json(c, 404, "{\"error\":\"not found\"}");
  }
}

int main(void) {
  int port = PORT_DEFAULT, s, one = 1;
  struct sockaddr_in a;
  const char* e;
  signal(SIGPIPE, SIG_IGN);
  if ((e = getenv("SAVES_HOME"))) HOME_ROOT = e;
  if ((e = getenv("SAVES_PORT"))) port = atoi(e);
  s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons((unsigned short)port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(s, (struct sockaddr*)&a, sizeof(a)) < 0 || listen(s, 8) < 0) {
    toast("Saves USB : deja lance (port 9124)");
    return 1;
  }
  toast("Saves USB pret : ouvre http://IP-PS5:9124");
  for (;;) {
    struct timeval tv = {5, 0};
    int c = accept(s, NULL, NULL);
    if (c < 0) continue;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    handle(c);
    close(c);
  }
}
