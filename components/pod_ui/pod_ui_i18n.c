/*
 * SPDX-License-Identifier: MIT
 */

#include "pod_ui_i18n.h"

#include <string.h>

#include "lvgl.h"

typedef struct {
    const char *en;
    const char *zh;
} tr_entry_t;

/* One array for the whole UI.  Add a language by adding another array and a
 * lookup function; switching language only changes the function pointer. */
static const tr_entry_t s_zh[] = {
    /* Chrome / navigation */
    {"NOW PLAYING", "正在播放"},
    {"NOW", "播放"},
    {"LIBRARY", "曲库"},
    {"FILES", "文件"},
    {"LISTEN", "收听"},
    {"SETTINGS", "设置"},
    {"COVER", "封面"},
    {"UP NEXT", "播放队列"},
    {"FAVORITES", "收藏"},
    {"LIKED TRACKS", "喜欢的歌曲"},
    {"LISTENING", "收听"},
    {"MOST PLAYED", "播放最多"},
    {"STORAGE", "存储"},
    {"TOUCH CALIBRATION", "触摸校准"},
    {"DAC2 / HAPTIC", "DAC2 / 触感"},
    {"EXPERIMENTAL", "实验性选项"},
    {"SIDELOAD APP", "侧载应用"},
    {"REBOOT MODE", "重启模式"},
    {"PLAYBACK", "播放"},
    {"DISPLAY", "显示"},
    {"SYSTEM", "系统"},

    /* Common controls */
    {LV_SYMBOL_LEFT "  BACK", LV_SYMBOL_LEFT "  返回"},
    {"Back", "返回"},
    {"OPEN", "打开"},
    {"CANCEL", "取消"},
    {"REFRESH", "刷新"},
    {"FORMAT", "格式化"},
    {"SAVE", "保存"},
    {"RESTART", "重启"},
    {"REBOOT", "重启"},
    {"CHOOSE", "选择"},
    {"BOOT", "启动"},
    {"SWITCH", "切换"},
    {LV_SYMBOL_PLUS "  ADD MUSIC FOLDER", LV_SYMBOL_PLUS "  添加音乐文件夹"},
    {"ADD THIS FOLDER", "添加此文件夹"},
    {LV_SYMBOL_LEFT "  PREV", LV_SYMBOL_LEFT "  上一页"},
    {"NEXT  " LV_SYMBOL_RIGHT, "下一页  " LV_SYMBOL_RIGHT},

    /* Library / files */
    {"Folder", "文件夹"},
    {"AUDIO", "音频"},
    {"Folder-first library", "文件夹优先曲库"},
    {"Favorites", "收藏"},
    {"Liked tracks across all folders", "所有文件夹中喜欢的歌曲"},
    {"Each folder is one playlist. Nested folders stay separate.",
     "每个文件夹是一个播放列表，嵌套文件夹保持独立。"},
    {"microSD not mounted", "microSD 未挂载"},
    {"Insert a card and reboot.", "插入存储卡后重启。"},
    {"microSD", "microSD"},
    {"Removable music library", "可移动音乐库"},
    {"Not mounted", "未挂载"},
    {"Internal", "内部存储"},
    {"User data / settings", "用户数据 / 设置"},
    {"Folder is empty", "文件夹为空"},
    {"No files or subfolders.", "没有文件或子文件夹。"},
    {"No music here", "这里没有音乐"},
    {"Put supported audio files in this folder.",
     "请将支持的音频文件放入此文件夹。"},
    {"Cannot open folder", "无法打开文件夹"},
    {"Check the SD card or filesystem.", "请检查 SD 卡或文件系统。"},
    {"No liked songs yet", "还没有喜欢的歌曲"},
    {"Tap the heart on Now Playing to add one.",
     "在正在播放页点击爱心添加。"},
    {"SELECT APP IMAGE", "选择应用镜像"},

    /* Now playing / lyrics */
    {"Nothing playing", "没有正在播放的歌曲"},
    {"Choose a folder in Library", "在曲库中选择文件夹"},
    {"Queue is empty", "队列为空"},
    {"Lyrics unavailable", "暂无歌词"},
    {"词", "词"},

    /* Listening */
    {"IDLE", "空闲"},
    {"PLAYING", "播放中"},
    {"PAUSED", "暂停"},
    {"ERROR", "错误"},
    {"RANK   TRACK", "排名   曲目"},
    {"PLAYS", "次数"},
    {"Play counts are disabled", "播放次数统计已关闭"},
    {"Enable Song play counts in Settings.",
     "请在设置中开启歌曲播放次数。"},
    {"No play counts yet", "还没有播放统计"},
    {"Play a few songs first.", "先播放几首歌。"},
    {"Unknown track", "未知曲目"},
    {"Choose a track", "选择曲目"},
    {"TOTAL PLAYS", "总播放次数"},
    {"UNIQUE", "曲目数"},
    {"counts off", "统计已关闭"},
    {"VIEW ALL", "查看全部"},
    {"Song play counts are disabled", "歌曲播放次数已关闭"},
    {"No plays recorded yet", "还没有播放记录"},
    {"No next track (repeat is off)", "没有下一首（循环已关闭）"},

    /* Settings root */
    {"Playback", "播放"},
    {"Gapless, auto-save, play counts, file sort, lyrics offset",
     "无缝播放、自动保存、播放次数、文件排序、歌词偏移"},
    {"Display", "显示"},
    {"Auto screen off, panel QSPI experiments",
     "自动熄屏、屏幕 QSPI 实验"},
    {"DAC2 / haptic", "DAC2 / 触感"},
    {"Touch feedback or bass shaker output", "触摸反馈或低音震动输出"},
    {"Storage", "存储"},
    {"Usage, format and playback-data save", "容量、格式化与播放数据保存"},
    {"System", "系统"},
    {"Touch calibration and sideload app", "触摸校准与侧载应用"},
    {"microSD ready", "microSD 就绪"},
    {"microSD missing", "microSD 未插入"},

    /* Playback settings */
    {"Gapless playback", "无缝播放"},
    {"Auto-save data", "自动保存数据"},
    {"Song play counts", "歌曲播放次数"},
    {"Sort files A-Z", "文件按 A-Z 排序"},
    {"LYRICS OFFSET", "歌词偏移"},
    {"Positive values show lyrics later; negative values show them earlier.",
     "正值让歌词显示更晚，负值更早。"},

    /* Display settings */
    {"Auto screen off", "自动熄屏"},
    {"Experimental options", "实验性选项"},
    {"Panel QSPI clock and other experiments", "屏幕 QSPI 时钟及其他实验"},
    {"Brightness is adjusted on the main Settings page.",
     "亮度在主设置页调整。"},
    {"Off", "关闭"},
    {"15 seconds", "15 秒"},
    {"30 seconds", "30 秒"},
    {"1 minute", "1 分钟"},
    {"5 minutes", "5 分钟"},
    {"Every song", "每首歌"},
    {"5 min", "5 分钟"},
    {"10 min", "10 分钟"},
    {"15 min", "15 分钟"},
    {"30 min", "30 分钟"},
    {"45 min", "45 分钟"},
    {"60 min", "60 分钟"},

    /* System settings */
    {"Touch calibration", "触摸校准"},
    {"Compensate raw CST820 coordinates", "补偿 CST820 原始坐标"},
    {"Sideload app", "侧载应用"},
    {"Inspect, install or boot the second app slot",
     "查看、安装或启动第二应用分区"},
    {"Storage usage, formatting and playback-data save are under Storage.",
     "容量、格式化和播放数据保存在“存储”中。"},
    {"Language", "语言"},
    {"English", "English"},
    {"中文", "中文"},

    /* Storage */
    {"USED %s / %s  FREE %s", "已用 %s / %s  可用 %s"},
    {"NOT MOUNTED", "未挂载"},
    {"SRAM", "SRAM"},
    {"PSRAM", "PSRAM"},
    {"TF", "TF"},
    {"LITTLEFS", "LITTLEFS"},
    {"NVS", "NVS"},
    {".CACHE", ".CACHE"},
    {"Internal storage", "内部存储"},
    {"Erase LittleFS user data", "清除 LittleFS 用户数据"},
    {"Playback data", "播放数据"},
    {"Save play count, song stats and last track now",
     "立即保存播放次数、统计和上次曲目"},
    {"Saved to NVS + LittleFS", "已保存到 NVS + LittleFS"},
    {"Tap FORMAT again to erase /littlefs", "再次点击 FORMAT 以清除 /littlefs"},
    {"Formatting...", "正在格式化..."},
    {"LittleFS formatted", "LittleFS 已格式化"},
    {"Format failed (partition missing?)", "格式化失败（分区缺失？）"},

    /* DAC2 / haptics */
    {"DAC2 output", "DAC2 输出"},
    {"FEEDBACK MODE", "反馈模式"},
    {"TOUCH", "触摸"},
    {"BASS", "低音"},
    {"Low-pass filter", "低通滤波"},
    {"LOW-PASS CUTOFF", "低通截止频率"},
    {"BASS GAIN", "低音增益"},
    {"Bass feedback runs the shaker with the music and reduces battery life.",
     "低音反馈会持续驱动震动器，降低续航。"},
    {"Bass feedback: stereo PCM is averaged to mono, low-pass filtered, "
     "gain-adjusted and sent to DAC2 (DIN 42, BCK 44, LRCK 43).",
     "低音反馈：立体声 PCM 混合为单声道，经低通和增益后送到 DAC2"
     "（DIN 42、BCK 44、LRCK 43）。"},
    {"Touch feedback: a short click on touch down, plus encoder-like ticks "
     "while a list scrolls. Music bass is muted in this mode.",
     "触摸反馈：按下时短促点击，列表滚动时提供类似编码器的刻度感；"
     "此模式下音乐低音静音。"},

    /* Experimental */
    {"Display 80 MHz QSPI", "屏幕 80 MHz QSPI"},
    {"Restart required", "需要重启"},
    {"The panel IO clock is fixed at boot; restart to apply the selection",
     "屏幕 IO 时钟在启动时固定，重启后生效"},
    {"Active: %d MHz. Restart to apply a change.",
     "当前：%d MHz。重启后生效。"},
    {"Selected: %d MHz. Active: %d MHz. Restart to apply.",
     "已选：%d MHz。当前：%d MHz。重启后生效。"},
    {"CO5300 QSPI pixel clock. 80 MHz doubles the pixel bandwidth of the "
     "460 x 460 RGB888 panel and shortens flush time; 40 MHz is the safe "
     "default. If the screen shows corruption at 80 MHz, select 40 MHz and "
     "restart.",
     "CO5300 QSPI 像素时钟。80 MHz 可将 460 x 460 RGB888 屏幕的像素带宽"
     "提高一倍并缩短刷新时间；40 MHz 是安全默认值。如果 80 MHz 出现花屏，"
     "请选择 40 MHz 并重启。"},

    /* Sideload */
    {"APP SLOT  /  app (ota_0)", "应用分区  /  app (ota_0)"},
    {"No valid app image", "没有有效的应用镜像"},
    {"Choose a .bin file below to install one.",
     "在下方选择 .bin 文件进行安装。"},
    {"Image is valid.", "镜像有效。"},
    {"Reboot to sideload", "重启到侧载应用"},
    {"Restart into the app slot", "重启进入应用分区"},
    {"Install app image", "安装应用镜像"},
    {"Select a .bin file from the SD card", "从 SD 卡选择 .bin 文件"},
    {"Writing... %d%%", "写入中... %d%%"},
    {"Writing the image. Do not power off the device.",
     "正在写入镜像，请勿断电。"},
    {"The file is checked for a valid app descriptor and checksum before it "
     "is written to the app slot.",
     "写入前会检查应用描述符和校验和。"},
    {"This reboot only", "仅本次重启"},
    {"Boot once; the next reset returns to factory",
     "启动一次，下次重启回到主固件"},
    {"Until power off", "直到断电"},
    {"Keep booting this slot until power is removed",
     "一直启动此分区，直到断电"},
    {"The bootloader reads the RTC command once and, in one-shot mode, "
     "clears it immediately.  In persistent mode the command survives "
     "esp_restart() but is lost when the RTC domain loses power.",
     "bootloader 读取一次 RTC 命令；一次性模式会立即清除，持久模式会"
     "在 esp_restart() 后保留，直到 RTC 域断电。"},

    /* Touch calibration */
    {"Touch compensation", "触摸补偿"},
    {"9-point quadratic fit in normalized raw space.",
     "在归一化原始坐标空间进行九点二次拟合。"},
    {"Compensates scale, rotation and edge bow.",
     "补偿缩放、旋转和边缘弯曲。"},
    {"Default mapping (no calibration saved)", "默认映射（未保存校准）"},
    {"START CALIBRATION", "开始校准"},
    {"RESET TO DEFAULT", "恢复默认"},
    {"Tap the four targets in order. Use Reset if the pointer is unusable.",
     "按顺序点击四个目标；若指针不可用请重置。"},
    {"Tap target %d / 9", "点击目标 %d / 9"},
    {"Fit error %.1f px", "拟合误差 %.1f px"},
    {"Calibration rejected", "校准被拒绝"},
};

static pod_ui_lang_fn s_lang = pod_ui_tr_en;

const char *pod_ui_tr_en(const char *key)
{
    return key;
}

const char *pod_ui_tr_zh(const char *key)
{
    if (!key) return "";
    for (size_t i = 0; i < sizeof(s_zh) / sizeof(s_zh[0]); i++) {
        if (strcmp(s_zh[i].en, key) == 0) return s_zh[i].zh;
    }
    return key;
}

void pod_ui_i18n_set(pod_ui_lang_fn fn)
{
    s_lang = fn ? fn : pod_ui_tr_en;
}

const char *pod_ui_i18n(const char *key)
{
    if (!key) return "";
    return s_lang(key);
}
