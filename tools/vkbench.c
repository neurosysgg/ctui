/* What a frame costs src/vk/ (ctui-wm's notes/mouse.md, s3): a screen of
 * text on a headless device, painted frame after frame --
 *   glide  a scroll layer over all but the first and last rows, drawn a
 *          pixel further up each frame, its text a row on (and the offset
 *          back to 0) each time it passes a cell's height
 *   rows   no layer: the text a whole row on every frame (every cell
 *          changes: a terminal's scroll, at the display's rate)
 *   idle   nothing changes
 * Per frame: the CPU's time for the cells, the flush (the sink's diff and
 * upload list) and the record, the card's for the recording (timestamps),
 * and the tiles painted. vkbench [W H SCALE120 [FRAMES]], defaults 2560
 * 1440 120 600 (the user's DP-1); 3840 2160 180 is the 4K screen at 1.5. */

#define _POSIX_C_SOURCE 200809L
#include "ctui.h"
#include "vk/vk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static VkInstance g_inst;
static VkPhysicalDevice g_phys;
static VkDevice g_dev;
static VkQueue g_queue;
static VkCommandPool g_pool;
static VkCommandBuffer g_cmd;
static VkFence g_fence;
static VkQueryPool g_qp;
static float g_period;

static int open_device(void) {
  VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                           .pApplicationName = "ctui vkbench",
                           .apiVersion = VK_API_VERSION_1_0};
  VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                              .pApplicationInfo = &app};
  if (vkCreateInstance(&ici, NULL, &g_inst) != VK_SUCCESS) {
    return -1;
  }
  uint32_t n = 16;
  VkPhysicalDevice devs[16];
  vkEnumeratePhysicalDevices(g_inst, &n, devs);
  uint32_t family = 0;
  for (uint32_t i = 0; i < n && !g_phys; i++) {
    uint32_t nq = 16;
    VkQueueFamilyProperties q[16];
    vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, q);
    for (uint32_t f = 0; f < nq; f++) {
      if ((q[f].queueFlags & VK_QUEUE_COMPUTE_BIT) && q[f].timestampValidBits) {
        g_phys = devs[i];
        family = f;
        break;
      }
    }
  }
  if (!g_phys) {
    return -1;
  }
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(g_phys, &props);
  g_period = props.limits.timestampPeriod;
  printf("device: %s\n", props.deviceName);
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                 .queueFamilyIndex = family,
                                 .queueCount = 1,
                                 .pQueuePriorities = &prio};
  VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                            .queueCreateInfoCount = 1,
                            .pQueueCreateInfos = &qci};
  if (vkCreateDevice(g_phys, &dci, NULL, &g_dev) != VK_SUCCESS) {
    return -1;
  }
  vkGetDeviceQueue(g_dev, family, 0, &g_queue);
  VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                 .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                 .queueFamilyIndex = family};
  VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                     .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                     .commandBufferCount = 1};
  VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                               .queryType = VK_QUERY_TYPE_TIMESTAMP,
                               .queryCount = 2};
  if (vkCreateCommandPool(g_dev, &pci, NULL, &g_pool) != VK_SUCCESS ||
      (cai.commandPool = g_pool, vkAllocateCommandBuffers(g_dev, &cai, &g_cmd)) !=
          VK_SUCCESS ||
      vkCreateFence(g_dev, &fci, NULL, &g_fence) != VK_SUCCESS ||
      vkCreateQueryPool(g_dev, &qpi, NULL, &g_qp) != VK_SUCCESS) {
    return -1;
  }
  return 0;
}

static void close_device(void) {
  if (g_dev) {
    vkDeviceWaitIdle(g_dev);
    vkDestroyQueryPool(g_dev, g_qp, NULL);
    vkDestroyFence(g_dev, g_fence, NULL);
    vkDestroyCommandPool(g_dev, g_pool, NULL);
    vkDestroyDevice(g_dev, NULL);
  }
  if (g_inst) {
    vkDestroyInstance(g_inst, NULL);
  }
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* line k of the text into cols cells: words of letters, made up but the
 * same each run */
static void line(CTUI_CELL *cells, int cols, unsigned k) {
  unsigned x = k * 2654435761u + 1;
  for (int c = 0; c < cols; c++) {
    x = x * 1103515245u + 12345u;
    CTUI_CELL *cell = &cells[c];
    cell->ch = (x >> 16) % 6 == 0 ? ' ' : 'a' + (x >> 8) % 26;
    cell->fg = (unsigned char)((k % 7) + 1);
    cell->bg = CTUI_COLOR_DEFAULT;
    cell->color_mode = CTUI_COLOR_MODE_BASIC;
  }
}

/* one frame recorded and run: the CPU's ns from t0 to the recording's end
 * into *cpu, the card's into *gpu; the tiles */
static unsigned paint(CTUI_VK *vk, uint64_t t0, uint64_t *cpu, uint64_t *gpu) {
  VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                 .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  vkResetCommandBuffer(g_cmd, 0);
  vkBeginCommandBuffer(g_cmd, &bi);
  vkCmdResetQueryPool(g_cmd, g_qp, 0, 2);
  vkCmdWriteTimestamp(g_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_qp, 0);
  unsigned n = ctui_vk_record(vk, g_cmd);
  vkCmdWriteTimestamp(g_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_qp, 1);
  vkEndCommandBuffer(g_cmd);
  *cpu = now_ns() - t0;
  VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                     .commandBufferCount = 1,
                     .pCommandBuffers = &g_cmd};
  vkQueueSubmit(g_queue, 1, &si, g_fence);
  vkWaitForFences(g_dev, 1, &g_fence, VK_TRUE, UINT64_MAX);
  vkResetFences(g_dev, 1, &g_fence);
  uint64_t ts[2] = {0, 0};
  vkGetQueryPoolResults(g_dev, g_qp, 0, 2, sizeof ts, ts, sizeof ts[0],
                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
  *gpu = (uint64_t)((double)(ts[1] - ts[0]) * g_period);
  return n;
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}

static void report(const char *mode, uint64_t *cpu, uint64_t *gpu,
                   unsigned long tiles, int frames) {
  qsort(cpu, (size_t)frames, sizeof *cpu, cmp_u64);
  qsort(gpu, (size_t)frames, sizeof *gpu, cmp_u64);
  printf("%-6s cpu median %7.3f ms p95 %7.3f | gpu median %7.3f ms p95 %7.3f "
         "| %lu tiles a frame\n",
         mode, cpu[frames / 2] / 1e6, cpu[frames * 95 / 100] / 1e6,
         gpu[frames / 2] / 1e6, gpu[frames * 95 / 100] / 1e6,
         tiles / (unsigned long)frames);
}

int main(int argc, char **argv) {
  unsigned w = argc > 3 ? (unsigned)atoi(argv[1]) : 2560;
  unsigned h = argc > 3 ? (unsigned)atoi(argv[2]) : 1440;
  int scale = argc > 3 ? atoi(argv[3]) : 120;
  int frames = argc > 4 ? atoi(argv[4]) : 600;
  if (frames < 2 || open_device() != 0) {
    fprintf(stderr, "vkbench: no device with a compute queue and timestamps\n");
    close_device();
    return 1;
  }
  ctui_log_init(E_ERR);
  CTUI_VK *vk = ctui_vk_new(g_phys, g_dev);
  int rows = 0, cols = 0;
  if (!vk || ctui_vk_resize(vk, w, h, scale, CTUI_VK_WORDS_BGRA8, &rows, &cols)) {
    fprintf(stderr, "vkbench: no %ux%u surface\n", w, h);
    ctui_vk_free(vk);
    close_device();
    return 1;
  }
  int gw = 0, gh = 0;
  ctui_cell_px(&gw, &gh);
  printf("%ux%u at scale %d: %dx%d cells of %dx%d px, %d frames\n", w, h,
         scale, cols, rows, gw, gh, frames);
  CTUI_SCREEN *s = ctui_screen_create(rows, cols);
  ctui_screen_set_sink(s, ctui_vk_screen_sink(), vk);
  uint64_t *cpu = malloc((size_t)frames * sizeof *cpu);
  uint64_t *gpu = malloc((size_t)frames * sizeof *gpu);
  const char *modes[] = {"idle", "rows", "glide"};
  for (int m = 0; m < 3; m++) {
    int lrows = rows - 2;
    unsigned top = 0;
    ctui_screen_layer(s, 0, 0, 0, 0, 0);
    for (int r = 0; r < rows; r++) {
      line(s->cells + (size_t)r * cols, cols,
           r == 0 || r == rows - 1 ? 1000u + (unsigned)r : top + (unsigned)r - 1);
    }
    if (m == 2) {
      ctui_screen_layer(s, 0, 1, 0, lrows, cols);
    }
    uint64_t g, c;
    ctui_screen_flush(s);
    paint(vk, now_ns(), &c, &g); /* the first frame: every tile, the glyphs */
    unsigned long tiles = 0;
    for (int f = 0; f < frames; f++) {
      uint64_t t0 = now_ns();
      if (m == 1 || (m == 2 && f % gh == 0 && f)) {
        top++;
        for (int r = 0; r < lrows; r++) {
          line(s->cells + (size_t)(1 + r) * cols, cols, top + (unsigned)r);
        }
      }
      if (m == 2) {
        /* the row below comes in as the layer goes up */
        line(ctui_screen_layer_cell(s, 0, lrows, 0), cols + 1,
             top + (unsigned)lrows);
        ctui_screen_layer_offset(s, 0, 0, f % gh);
      }
      ctui_screen_flush(s);
      tiles += paint(vk, t0, &cpu[f], &gpu[f]);
    }
    report(modes[m], cpu, gpu, tiles, frames);
  }
  free(cpu);
  free(gpu);
  ctui_screen_free(s);
  ctui_vk_free(vk);
  close_device();
  return 0;
}
