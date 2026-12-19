#include "mycelium.h"
#include <pwd.h>

struct unit units[UNIT_CAP];
int control_fd = -1;
bool shutting_down;
const char *start_stack[UNIT_CAP];
int start_depth;
bool defer_console_start = true;
bool boot_status_enabled;

static void manager_maintenance(void) {
  reap_children();
  check_timers();
  check_watchdogs();
}

static void add_control_fd(struct pollfd *fds, nfds_t *nfds) {
  if (control_fd < 0) { return; }
  fds[*nfds] = (struct pollfd){.fd = control_fd, .events = POLLIN};
  ++*nfds;
}

static void add_journal_fds(struct pollfd *fds, struct unit **journal_units, nfds_t *nfds) {
  for (size_t i = 0; i < UNIT_CAP && *nfds < UNIT_CAP + 1; ++i) {
    if (!units[i].used || units[i].journal.fd < 0) { continue; }
    journal_units[*nfds] = &units[i];
    fds[*nfds] = (struct pollfd){.fd = units[i].journal.fd, .events = POLLIN | POLLHUP};
    ++*nfds;
  }
}

static nfds_t build_pollset(struct pollfd *fds, struct unit **journal_units) {
  nfds_t nfds = 0;
  add_control_fd(fds, &nfds);
  add_journal_fds(fds, journal_units, &nfds);
  return nfds;
}

static bool control_event_ready(const struct pollfd *fds) {
  return control_fd >= 0 && (fds[0].revents & POLLIN) != 0;
}

static nfds_t first_journal_event_index(void) {
  return control_fd >= 0 ? 1 : 0;
}

static void dispatch_journal_events(struct pollfd *fds, struct unit **journal_units, nfds_t start, nfds_t nfds) {
  for (nfds_t i = start; i < nfds; ++i) {
    if ((fds[i].revents & (POLLIN | POLLHUP)) == 0) { continue; }
    struct unit *unit = journal_units[i];
    if (unit->journal.fd == fds[i].fd) { journal_read(unit, &unit->journal); }
  }
}

static void dispatch_poll_events(struct pollfd *fds, struct unit **journal_units, nfds_t nfds) {
  if (control_event_ready(fds)) { handle_control_client(); }
  dispatch_journal_events(fds, journal_units, first_journal_event_index(), nfds);
}

static void supervisor_poll_once(void) {
  struct pollfd fds[UNIT_CAP + 1];
  struct unit *journal_units[UNIT_CAP + 1] = {0};
  nfds_t nfds = build_pollset(fds, journal_units);
  if (poll(fds, nfds, next_poll_timeout_ms()) <= 0) { return; }
  dispatch_poll_events(fds, journal_units, nfds);
}

char console_user[33];
char **console_argv;

static bool load_console_user(void) {
  FILE *file = fopen("/run/console-user", "r");
  if (!file) { return errno == ENOENT; }
  size_t len = fread(console_user, 1, sizeof(console_user), file);
  bool valid = !ferror(file) && len > 0 && len < sizeof(console_user) && !memchr(console_user, 0, len);
  fclose(file);
  if (!valid) { return false; }
  return getpwnam(console_user) != NULL;
}

int main(int argc, char **argv) {
  if (!load_console_user()) {
    fprintf(stderr, "mycelium: invalid or unknown console user: %.*s\n", 32, console_user);
    syscall(SYS_SPORE_SHUTDOWN, 0);
    return 1;
  }
  load_environment_file("/etc/environment");
  ensure_dir("/run/mycelium");
  ensure_dir("/var/log");
  ensure_dir("/var/lib/mycelium");
  append_log_file("/var/log/syslog", "");
  append_log_file("/var/log/messages", "");
  append_log_file("/var/log/cron", "");
  append_log_file("/var/log/boot.log", "");
  append_log_file("/var/log/kern.log", "");
  boot_banner();
  boot_statusf("Opened system log files.");
  sync_kernel_log(true);
  load_units();
  boot_statusf("Loaded mycelium unit files.");
  setup_control_socket();
  if (control_fd >= 0) { boot_statusf("Started mycelium control socket."); }

  char err[160] = {0};
  boot_status_enabled = true;
  (void)start_unit_name("multi-user.target", err, sizeof(err));
  boot_infof("spore: mycelium starting, reached multi-user.target");
  boot_statusf("Started interactive Spore console.");
  struct unit *console = unit_by_name("console.service");
  if (console != NULL) { console->boot_reported = true; }
  boot_run_login_banner();
  fflush(stdout);
  defer_console_start = false;
  if (argc > 1) { console_argv = argv + 1; }
  (void)start_unit_name("console.service", err, sizeof(err));
  console_argv = NULL; // Later starts use the configured login shell.
  boot_status_enabled = false;

  for (;;) {
    manager_maintenance();
    sync_kernel_log(false);
    supervisor_poll_once();
  }
}
