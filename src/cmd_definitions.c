#include "cmd_definitions.h"
#include "input.h"
#include "nosleep.h"
#include "parser.h"
#include "promote.h"
#include "reboot.h"
#include "version.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vitasdk.h>
#include <appmgr.h>
#include <psp2/display.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <kernel/iofilemgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <power.h>
#include <psp2/rtc.h>
#include <taihen.h>

#define COUNT_OF(arr) (sizeof(arr) / sizeof(arr[0]))
#define CMD_RESPONSE_MAX 2048

static bool validate_press(char **arg_list, size_t arg_count,
    char *res_msg);
static bool validate_release(char **arg_list, size_t arg_count,
    char *res_msg);
static bool validate_wait(char **arg_list, size_t arg_count,
    char *res_msg);
static bool append_help_line(char **cursor, size_t *remaining,
    size_t command_width, const char *command,
    const char *description);

const cmd_definition cmd_definitions[] = {
    {.name = "battery", .description = "Show battery percentage", .min_arg_count = 0, .max_arg_count = 0, .validator = NULL, .executor = &cmd_battery},
    {.name = "destroy", .description = "Kill all running applications (legacy alias)", .min_arg_count = 0, .max_arg_count = 0, .validator = NULL, .executor = &cmd_destroy},
    {.name = "help", .description = "Display this help screen", .min_arg_count = 0, .max_arg_count = 0, .validator = NULL, .executor = &cmd_help},
    {.name = "kill", .description = "Kill an app by Title ID (legacy alias)", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_kill},
    {.name = "launch", .description = "Launch an app by Title ID", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_launch},
    {.name = "nosleep", .description = "Control automatic suspend prevention", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_nosleep},
    {.name = "press", .description = "Press or position a synthetic input", .min_arg_count = 1, .max_arg_count = 4, .validator = &validate_press, .executor = &cmd_press},
    {.name = "promote", .description = "Promote an extracted app directory", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_promote},
    {.name = "quit", .description = "Quit an app by Title ID, or all apps", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_quit},
    {.name = "reboot", .description = "Reboot the console", .min_arg_count = 0, .max_arg_count = 0, .validator = NULL, .executor = &cmd_reboot},
    {.name = "release", .description = "Release a synthetic input", .min_arg_count = 1, .max_arg_count = 2, .validator = &validate_release, .executor = &cmd_release},
    {.name = "screen", .description = "Turn the screen on or off", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_screen},
    {.name = "screenshot", .description = "Take screenshot (time-stamped)", .min_arg_count = 0, .max_arg_count = 0, .validator = NULL, .executor = &cmd_screenshot},
    {.name = "uninstall", .description = "Uninstall an app by Title ID", .min_arg_count = 1, .max_arg_count = 1, .validator = NULL, .executor = &cmd_uninstall},
    {.name = "version", .description = "Display the Vita Companion version", .min_arg_count = 0, .max_arg_count = 0, .validator = NULL, .executor = &cmd_version},
    {.name = "wait", .description = "Wait for a duration such as 100ms or 3s", .min_arg_count = 1, .max_arg_count = 1, .validator = &validate_wait, .executor = &cmd_wait}
};

/* Custom VitaDeck commands retained from the fork. */
void cmd_destroy(char **arg_list, size_t arg_count, char *res_msg)
{
  (void)arg_list;
  (void)arg_count;
  sceAppMgrDestroyOtherApp();
  strcpy(res_msg, "Apps destroyed.\n");
}

void cmd_kill(char **arg_list, size_t arg_count, char *res_msg)
{
  (void)arg_count;
  if (sceAppMgrDestroyAppByName(arg_list[1]) < 0)
    strcpy(res_msg, "Error: cannot kill the app. Is the TITLEID correct?\n");
  else
    strcpy(res_msg, "Killed.\n");
}

void cmd_battery(char **arg_list, size_t arg_count, char *res_msg)
{
  int percent;
  int charging;
  (void)arg_list;
  (void)arg_count;
  percent = scePowerGetBatteryLifePercent();
  charging = scePowerIsBatteryCharging();
  if (percent >= 0)
    snprintf(res_msg, CMD_RESPONSE_MAX, "Battery: %d%% (%s)\n", percent,
      charging ? "Charging" : "Not charging");
  else
    strcpy(res_msg, "Error: Could not read battery percentage\n");
}

static int (*shellShot)(void);
static int shellshot_initialized;
static int shellshot_available;

typedef struct {
  char latest_path[512];
  SceDateTime latest_time;
  int found;
} ScreenshotSearchCtx;

static int screenshot_time_is_newer(const SceDateTime *left,
    const SceDateTime *right)
{
  if (left->year != right->year) return left->year > right->year;
  if (left->month != right->month) return left->month > right->month;
  if (left->day != right->day) return left->day > right->day;
  if (left->hour != right->hour) return left->hour > right->hour;
  if (left->minute != right->minute) return left->minute > right->minute;
  return left->second > right->second;
}

static int screenshot_module_get_offset(SceUID modid, int segidx,
    uint32_t offset, void *stub_out)
{
  SceKernelModuleInfo info;
  if (segidx < 0 || segidx > 3 || stub_out == NULL) return -1;
  sceClibMemset(&info, 0, sizeof(info));
  info.size = sizeof(info);
  if (sceKernelGetModuleInfo(modid, &info) < 0 ||
      offset >= info.segments[segidx].memsz) return -1;
  *(uint32_t *)stub_out = (uint32_t)(info.segments[segidx].vaddr + offset);
  return 0;
}

static void screenshot_init_shellshot(void)
{
  tai_module_info_t info;
  int offset = -1;
  if (shellshot_initialized) return;
  shellshot_initialized = 1;
  sceClibMemset(&info, 0, sizeof(info));
  info.size = sizeof(info);
  if (taiGetModuleInfo("SceShell", &info) < 0) return;
  switch (info.module_nid) {
    case 0x0552F692: offset = 0x14a928; break;
    case 0x6CB01295: case 0xEAB89D5C: offset = 0x142d5c; break;
    case 0x5549BF1F: offset = 0x14a980; break;
    case 0x34B4D82E: case 0x12DAC0F3: case 0x0703C828:
    case 0x2053B5A5: case 0xF476E785: case 0x939FFBE9:
    case 0x734D476A: case 0xE6A02F2B: case 0x587F9CED:
      offset = 0x142db4; break;
    default: return;
  }
  if (screenshot_module_get_offset(info.modid, 0, (uint32_t)(offset | 1),
      &shellShot) == 0 && shellShot != NULL)
    shellshot_available = 1;
}

static char screenshot_tolower(char c)
{
  return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

static int screenshot_has_jpg_extension(const char *name)
{
  size_t len = strlen(name);
  return len > 4 && screenshot_tolower(name[len - 4]) == '.' &&
    screenshot_tolower(name[len - 3]) == 'j' &&
    screenshot_tolower(name[len - 2]) == 'p' &&
    screenshot_tolower(name[len - 1]) == 'g';
}

static void screenshot_find_newest(const char *dir_path,
    ScreenshotSearchCtx *ctx)
{
  SceUID dfd = sceIoDopen(dir_path);
  SceIoDirent entry;
  if (dfd < 0) return;
  while (sceIoDread(dfd, &entry) > 0) {
    char full_path[512];
    if (!strcmp(entry.d_name, ".") || !strcmp(entry.d_name, "..")) continue;
    if (snprintf(full_path, sizeof(full_path), "%s/%s", dir_path,
        entry.d_name) >= (int)sizeof(full_path)) continue;
    if (SCE_S_ISDIR(entry.d_stat.st_mode)) {
      screenshot_find_newest(full_path, ctx);
    } else if (screenshot_has_jpg_extension(entry.d_name) &&
        (!ctx->found || screenshot_time_is_newer(&entry.d_stat.st_mtime,
            &ctx->latest_time))) {
      ctx->latest_time = entry.d_stat.st_mtime;
      strncpy(ctx->latest_path, full_path, sizeof(ctx->latest_path) - 1);
      ctx->latest_path[sizeof(ctx->latest_path) - 1] = '\0';
      ctx->found = 1;
    }
  }
  sceIoDclose(dfd);
}

void cmd_screenshot(char **arg_list, size_t arg_count, char *res_msg)
{
  ScreenshotSearchCtx ctx;
  int ret;
  char target_path[128];
  int move_ret;
  (void)arg_list;
  (void)arg_count;
  screenshot_init_shellshot();
  if (!shellshot_available || shellShot == NULL) {
    strcpy(res_msg, "[ERROR] shellShot() not available.\n");
    return;
  }
  ret = shellShot();
  sceKernelDelayThread(3 * 1000 * 1000);
  sceClibMemset(&ctx, 0, sizeof(ctx));
  screenshot_find_newest("ux0:/picture/SCREENSHOT", &ctx);
  if (!ctx.found) {
    snprintf(res_msg, CMD_RESPONSE_MAX,
      "[WARN] Shot triggered (0x%X), but file not found.\n", ret);
    return;
  }
  snprintf(target_path, sizeof(target_path),
    "ux0:/picture/SCREENSHOT/%04d-%02d-%02d-%02d%02d%02d.jpg",
    ctx.latest_time.year, ctx.latest_time.month, ctx.latest_time.day,
    ctx.latest_time.hour, ctx.latest_time.minute, ctx.latest_time.second);
  move_ret = sceIoRename(ctx.latest_path, target_path);
  if (move_ret >= 0)
    snprintf(res_msg, CMD_RESPONSE_MAX, "[OK] Saved: %s\n", target_path);
  else
    snprintf(res_msg, CMD_RESPONSE_MAX,
      "[WARN] Move failed (0x%X).\nSource: %s\nTarget: %s\n",
      move_ret, ctx.latest_path, target_path);
}

extern volatile int run;
extern volatile int net_connected;

const cmd_definition *cmd_get_definition(char *cmd_name) {
  for (unsigned int i = 0; i < COUNT_OF(cmd_definitions); i++) {
    if (!strcmp(cmd_name, cmd_definitions[i].name)) {
      return &(cmd_definitions[i]);
    }
  }

  return NULL;
}

void cmd_help(char **arg_list, size_t arg_count, char *res_msg) {
  char *cursor = res_msg;
  size_t remaining = CMD_RESPONSE_MAX;
  size_t longest_cmd = strlen("Command");

  (void)arg_list;
  (void)arg_count;
  res_msg[0] = '\0';

  for (size_t i = 0; i < COUNT_OF(cmd_definitions); ++i) {
    size_t cmd_length = strlen(cmd_definitions[i].name);

    if (cmd_length > longest_cmd) {
      longest_cmd = cmd_length;
    }
  }

  if (!append_help_line(&cursor, &remaining, longest_cmd,
      "Command", "Description"))
    return;

  for (size_t i = 0; i < COUNT_OF(cmd_definitions); ++i) {
    if (!append_help_line(&cursor, &remaining, longest_cmd,
        cmd_definitions[i].name, cmd_definitions[i].description))
      return;
  }
}

static bool append_help_line(char **cursor, size_t *remaining,
    size_t command_width, const char *command,
    const char *description)
{
  size_t command_length = strlen(command);
  size_t description_length = strlen(description);
  size_t padding = command_width > command_length ?
    command_width - command_length : 0;
  size_t line_length = command_length + padding + 2 +
    description_length + 1;

  if (line_length >= *remaining)
    return false;

  memcpy(*cursor, command, command_length);
  *cursor += command_length;
  memset(*cursor, ' ', padding);
  *cursor += padding;
  memcpy(*cursor, "\t\t", 2);
  *cursor += 2;
  memcpy(*cursor, description, description_length);
  *cursor += description_length;
  *(*cursor)++ = '\n';
  **cursor = '\0';
  *remaining -= line_length;
  return true;
}


void cmd_quit(char **arg_list, size_t arg_count, char *res_msg) {
  if (!strcmp(arg_list[1], "all")) {
    sceAppMgrDestroyOtherApp();
    strcpy(res_msg, "Apps quit.\n");
  } else if (sceAppMgrDestroyAppByName(arg_list[1]) < 0) {
    strcpy(res_msg, "Error: cannot quit the app. Is the TITLEID correct?\n");
  } else {
    strcpy(res_msg, "Quit.\n");
  }
}

void cmd_nosleep(char **arg_list, size_t arg_count, char *res_msg) {
  char *state = arg_list[1];

  if (!strcmp(state, "on")) {
    nosleep_set_enabled(true);
    strcpy(res_msg, "No-sleep enabled.\n");
  } else if (!strcmp(state, "off")) {
    nosleep_set_enabled(false);
    strcpy(res_msg, "No-sleep disabled.\n");
  } else if (!strcmp(state, "status")) {
    strcpy(res_msg, nosleep_is_enabled() ? "No-sleep enabled.\n" : "No-sleep disabled.\n");
  } else {
    strcpy(res_msg, "Error: param should be 'on', 'off' or 'status'\n");
  }
}

void cmd_launch(char **arg_list, size_t arg_count, char *res_msg) {
  char uri[32];

  snprintf(uri, 32, "psgm:play?titleid=%s", arg_list[1]);

  if (sceAppMgrLaunchAppByUri(0x20000, uri) < 0) {
    strcpy(res_msg, "Error: cannot launch the app. Is the TITLEID correct?\n");
  } else {
    strcpy(res_msg, "Launched.\n");
  }
}

void cmd_reboot(char **arg_list, size_t arg_count, char *res_msg) {
  (void)arg_list;
  (void)arg_count;

  reboot_request();
  strcpy(res_msg, "Rebooting...\n");
}

void cmd_promote(char **arg_list, size_t arg_count, char *res_msg) {
  int result;

  (void)arg_count;
  result = promote_directory(arg_list[1]);
  switch (result) {
    case 0:
      strcpy(res_msg, "Promoted.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_NOT_DIRECTORY:
      strcpy(res_msg, "Error: Only directory paths are supported; VPK files are not supported.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_PATH_TOO_LONG:
      strcpy(res_msg, "Error: Directory path is too long.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_INVALID_LAYOUT:
      strcpy(res_msg, "Error: Directory does not contain a promotable Vita application.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_INVALID_SFO:
      strcpy(res_msg, "Error: sce_sys/param.sfo is malformed.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_INVALID_TITLE_ID:
      strcpy(res_msg, "Error: TITLE_ID must contain exactly nine uppercase characters.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_NO_MEMORY:
      strcpy(res_msg, "Error: Not enough memory to prepare the directory.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_INCOMPLETE_IO:
      strcpy(res_msg, "Error: Could not completely read or write promotion metadata.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_API_UNAVAILABLE:
      strcpy(res_msg, "Error: Promotion API is unavailable.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_BUSY:
      strcpy(res_msg, "Error: Promotion service is busy.\n");
      break;
    default:
      snprintf(res_msg, CMD_RESPONSE_MAX,
        "Error: Could not promote directory (0x%08X).\n",
        (uint32_t)result);
      break;
  }
}

void cmd_uninstall(char **arg_list, size_t arg_count, char *res_msg) {
  int result;

  (void)arg_count;
  result = uninstall_title(arg_list[1]);
  switch (result) {
    case 0:
      strcpy(res_msg, "Uninstalled.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_INVALID_TITLE_ID:
      strcpy(res_msg, "Error: TITLE_ID must contain exactly nine uppercase characters.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_API_UNAVAILABLE:
      strcpy(res_msg, "Error: Promotion API is unavailable.\n");
      break;
    case VITACOMPANION_PROMOTE_ERROR_BUSY:
      strcpy(res_msg, "Error: Promotion service is busy.\n");
      break;
    default:
      snprintf(res_msg, CMD_RESPONSE_MAX,
        "Error: Could not uninstall app (0x%08X).\n",
        (uint32_t)result);
      break;
  }
}

void cmd_screen(char **arg_list, size_t arg_count, char *res_msg) {
  char *state = arg_list[1];

  if (!strcmp(state, "on")) {
    scePowerRequestDisplayOn();
    strcpy(res_msg, "Turning display on...\n");
  } else if (!strcmp(state, "off")) {
    scePowerRequestDisplayOff();
    strcpy(res_msg, "Turning display off...\n");
  } else {
    strcpy(res_msg, "Error: param should be 'on' or 'off'\n");
  }
}

static bool validate_press(char **arg_list, size_t arg_count,
    char *res_msg)
{
  vitacompanion_input_action action;
  int result = vitacompanion_parse_press(arg_list, arg_count, &action);

  if (result < 0) {
    strcpy(res_msg, vitacompanion_input_parse_error(result));
    return false;
  }
  return true;
}

static bool validate_release(char **arg_list, size_t arg_count,
    char *res_msg)
{
  vitacompanion_input_action action;
  int result = vitacompanion_parse_release(arg_list, arg_count, &action);

  if (result < 0) {
    strcpy(res_msg, vitacompanion_input_parse_error(result));
    return false;
  }
  return true;
}

static bool validate_wait(char **arg_list, size_t arg_count,
    char *res_msg)
{
  uint32_t duration_ms;

  (void)arg_count;
  if (!parse_wait_duration_ms(arg_list[1], &duration_ms)) {
    strcpy(res_msg, "Error: Invalid duration.\n");
    return false;
  }
  return true;
}

void cmd_press(char **arg_list, size_t arg_count, char *res_msg)
{
  vitacompanion_input_action action;

  if (!input_is_ready()) {
    strcpy(res_msg, "Error: Input simulation is unavailable.\n");
    return;
  }

  if (vitacompanion_parse_press(arg_list, arg_count, &action) < 0 ||
      input_apply(&action) < 0) {
    strcpy(res_msg, "Error: Could not apply synthetic input.\n");
    return;
  }

  strcpy(res_msg, "Input pressed.\n");
}

void cmd_release(char **arg_list, size_t arg_count, char *res_msg)
{
  vitacompanion_input_action action;

  if (!input_is_ready()) {
    strcpy(res_msg, "Error: Input simulation is unavailable.\n");
    return;
  }

  if (vitacompanion_parse_release(arg_list, arg_count, &action) < 0 ||
      input_apply(&action) < 0) {
    strcpy(res_msg, "Error: Could not release synthetic input.\n");
    return;
  }

  strcpy(res_msg, "Input released.\n");
}

void cmd_wait(char **arg_list, size_t arg_count, char *res_msg)
{
  uint32_t duration_ms;

  (void)arg_count;
  if (!parse_wait_duration_ms(arg_list[1], &duration_ms)) {
    strcpy(res_msg, "Error: Invalid duration.\n");
    return;
  }

  while (duration_ms > 0 && run && net_connected) {
    uint32_t delay_ms = duration_ms > 50 ? 50 : duration_ms;
    sceKernelDelayThread(delay_ms * 1000);
    duration_ms -= delay_ms;
  }

  if (run && net_connected)
    strcpy(res_msg, "Waited.\n");
}

void cmd_version(char **arg_list, size_t arg_count, char *res_msg)
{
  (void)arg_list;
  (void)arg_count;

  if (version_format(res_msg, CMD_RESPONSE_MAX) < 0)
    strcpy(res_msg, "Error: Could not read module version.\n");
}
