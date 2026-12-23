/*
*   This file is part of Luma3DS
*   Copyright (C) 2016-2021 Aurora Wright, TuxSH
*   Copyright (C) 2026 ELVES
*
*   This program is free software: you can redistribute it and/or modify
*   it under the terms of the GNU General Public License as published by
*   the Free Software Foundation, either version 3 of the License, or
*   (at your option) any later version.
*
*   This program is distributed in the hope that it will be useful,
*   but WITHOUT ANY WARRANTY; without even the implied warranty of
*   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*   GNU General Public License for more details.
*
*   You should have received a copy of the GNU General Public License
*   along with this program.  If not, see <http://www.gnu.org/licenses/>.
*
*   Additional Terms 7.b and 7.c of GPLv3 apply to this file:
*       * Requiring preservation of specified reasonable legal notices or
*         author attributions in that material or in the Appropriate Legal
*         Notices displayed by works containing it.
*       * Prohibiting misrepresentation of the origin of that material,
*         or requiring that modified versions of such material be marked in
*         reasonable ways as different from the original version.
*/

// バッテリーの画面（残量・電圧・温度、残り時間の推定、グラフ、CSV への書き出し）。
// 記録と画面はどちらもメニューのスレッドだけで動くので、ロックは使わない

#include <3ds.h>
#include "fork_compat.h"
#include "menus/battery.h"
#include "menus/lang.h"
#include "draw.h"
#include "fmt.h"
#include "ifile.h"
#include "memory.h"
#include "menu.h"
#include "utils.h"
#include "csvc.h"

#define BATTERY_HISTORY_SIZE        120
#define BATTERY_SAMPLE_INTERVAL_S   30
#define BATTERY_RATE_MIN_SAMPLES    5       // 残り時間を推定するのに要る記録の数
#define BATTERY_CLOCK_JUMP_MS       5000    // 本体の時計がシステムの刻みよりこれ以上進むか戻るかしたら、記録が途切れたとみなす
#define BATTERY_GRAPH_COLS          46
#define BATTERY_GRAPH_ROWS          8
#define BATTERY_CSV_PATH            "/luma/battery.csv"

#define BATTERY_FLAG_CHARGING       1
#define BATTERY_FLAG_ADAPTER        2
#define BATTERY_FLAG_GAP            4       // 前の記録とのあいだに途切れ（スリープなど）があった

#define BATTERY_PCT_MAX             25600

typedef struct BatterySample
{
    u32 timeSec;        // 記録を始めてからの秒数
    u16 pctQ8;
    u16 milliVolts;
    s8  temperature;
    u8  flags;
} BatterySample;

static BatterySample g_samples[BATTERY_HISTORY_SIZE];
static u32 g_sampleCount;
static u32 g_sampleHead;

static bool g_attempted;
static u64  g_lastAttemptTick;

static BatteryReading g_now;
static u8   g_ptmLevel;
static bool g_charging;
static bool g_adapter;

static bool g_statsValid;
static bool g_gapPending;
static u64  g_startMs;
static u64  g_lastMs;
static u64  g_lastTick;
static u16  g_startPctQ8;
static u32  g_phaseStartSec;
static u16  g_phaseStartPctQ8;
static BatteryReading g_min;
static BatteryReading g_max;
static u32  g_plugEvents;

static u8   g_mcuVersion[2];
static bool g_mcuVersionRead;
static u8   g_mcuInfo[10];
static bool g_mcuInfoRead;

// ---------------------------------------------------------------- 読み取り

// libctru の MCUHWC_ReadRegister と同じ要求を、渡されたハンドルで送る
static Result batteryReadRegister(Handle handle, u8 reg, void *data, u32 size)
{
    u32 *cmdbuf = getThreadCommandBuffer();
    Result res;

    cmdbuf[0] = IPC_MakeHeader(0x1, 2, 2); // 0x10082
    cmdbuf[1] = reg;
    cmdbuf[2] = size;
    cmdbuf[3] = IPC_Desc_Buffer(size, IPC_BUFFER_W);
    cmdbuf[4] = (u32)data;

    res = svcSendSyncRequest(handle);
    return R_FAILED(res) ? res : (Result)cmdbuf[1];
}

static Result batteryOpenMcu(Handle *handle)
{
    Result res;

    if (!isServiceUsable("mcu::HWC"))
        return -1;

    res = srvGetServiceHandle(handle, "mcu::HWC");
    // ほかのプロセスが使っていて空きが無いときは、そのセッションを借りる（新しい方のメニューと同じ）
    if (R_FAILED(res))
        res = svcControlService(SERVICEOP_STEAL_CLIENT_SESSION, handle, "mcu::HWC");
    return res;
}

bool Battery_Read(BatteryReading *out)
{
    Handle handle = 0;
    u8 data[4];
    Result res;

    if (R_FAILED(batteryOpenMcu(&handle)))
        return false;

    res = batteryReadRegister(handle, 0x0A, data, sizeof(data));

    if (!g_mcuVersionRead)
        g_mcuVersionRead = R_SUCCEEDED(batteryReadRegister(handle, 0x00, g_mcuVersion, sizeof(g_mcuVersion)));
    if (!g_mcuInfoRead)
        g_mcuInfoRead = R_SUCCEEDED(batteryReadRegister(handle, 0x7F, g_mcuInfo, sizeof(g_mcuInfo)));

    svcCloseHandle(handle);

    if (R_FAILED(res))
        return false;

    u32 pctQ8 = (u32)data[1] * 256 + data[2];

    out->temperature = (s8)data[0];
    out->pctQ8 = (u16)(pctQ8 > BATTERY_PCT_MAX ? BATTERY_PCT_MAX : pctQ8);
    out->milliVolts = (u16)(data[3] * 20);
    return true;
}

static bool batteryReadPtm(void)
{
    u8 charging = 0;
    bool ok;

    if (!isServiceUsable("ptm:u") || R_FAILED(ptmuInit()))
        return false;

    ok = R_SUCCEEDED(PTMU_GetBatteryChargeState(&charging)) &&
         R_SUCCEEDED(PTMU_GetAdapterState(&g_adapter)) &&
         R_SUCCEEDED(PTMU_GetBatteryLevel(&g_ptmLevel));
    if (ok)
        g_charging = charging != 0;

    ptmuExit();
    return ok;
}

// ---------------------------------------------------------------- 記録

static u32 batteryElapsedSec(void)
{
    return (u32)((g_lastMs - g_startMs) / 1000);
}

static const BatterySample *batteryGetSample(u32 index)
{
    u32 base = (g_sampleHead + BATTERY_HISTORY_SIZE - g_sampleCount) % BATTERY_HISTORY_SIZE;
    return &g_samples[(base + index) % BATTERY_HISTORY_SIZE];
}

static void batteryPushSample(void)
{
    BatterySample *s = &g_samples[g_sampleHead];

    s->timeSec = batteryElapsedSec();
    s->pctQ8 = g_now.pctQ8;
    s->milliVolts = g_now.milliVolts;
    s->temperature = g_now.temperature;
    s->flags = (u8)((g_charging ? BATTERY_FLAG_CHARGING : 0) | (g_adapter ? BATTERY_FLAG_ADAPTER : 0) |
                    (g_gapPending ? BATTERY_FLAG_GAP : 0));
    g_gapPending = false;

    g_sampleHead = (g_sampleHead + 1) % BATTERY_HISTORY_SIZE;
    if (g_sampleCount < BATTERY_HISTORY_SIZE)
        ++g_sampleCount;
}

static void batteryResetStats(void)
{
    g_sampleCount = 0;
    g_sampleHead = 0;
    g_statsValid = false;
    g_gapPending = false;
    g_plugEvents = 0;
}

static bool batteryRefresh(void)
{
    bool wasCharging = g_charging;

    if (!Battery_Read(&g_now) || !batteryReadPtm())
        return false;

    u64 nowMs = osGetTime();
    u64 tick = svcGetSystemTick();

    // 本体の時計が大きく戻されたら、それまでの記録とは時間がつながらないので始めからにする。
    // わずかな戻りは時計の補正とみなして、時間が進んでいないものとして扱う
    if (g_statsValid && nowMs < g_lastMs)
    {
        if (g_lastMs - nowMs > BATTERY_CLOCK_JUMP_MS)
            batteryResetStats();
        else
            nowMs = g_lastMs;
    }

    if (!g_statsValid)
    {
        g_startMs = nowMs;
        g_startPctQ8 = g_now.pctQ8;
        g_phaseStartSec = 0;
        g_phaseStartPctQ8 = g_now.pctQ8;
        g_min = g_now;
        g_max = g_now;
        g_statsValid = true;
    }
    else
    {
        if (nowMs - g_lastMs > (tick - g_lastTick) / (SYSCLOCK_ARM11 / 1000) + BATTERY_CLOCK_JUMP_MS)
            g_gapPending = true;

        if (g_now.pctQ8 < g_min.pctQ8) g_min.pctQ8 = g_now.pctQ8;
        if (g_now.pctQ8 > g_max.pctQ8) g_max.pctQ8 = g_now.pctQ8;
        if (g_now.milliVolts < g_min.milliVolts) g_min.milliVolts = g_now.milliVolts;
        if (g_now.milliVolts > g_max.milliVolts) g_max.milliVolts = g_now.milliVolts;
        if (g_now.temperature < g_min.temperature) g_min.temperature = g_now.temperature;
        if (g_now.temperature > g_max.temperature) g_max.temperature = g_now.temperature;

        if (g_charging != wasCharging)
        {
            g_phaseStartSec = (u32)((nowMs - g_startMs) / 1000);
            g_phaseStartPctQ8 = g_now.pctQ8;
            ++g_plugEvents;
        }
    }

    g_lastMs = nowMs;
    g_lastTick = tick;
    return true;
}

void Battery_Sample(void)
{
    u64 tick = svcGetSystemTick();

    if (g_attempted && tick - g_lastAttemptTick < (u64)BATTERY_SAMPLE_INTERVAL_S * SYSCLOCK_ARM11)
        return;

    g_attempted = true;
    g_lastAttemptTick = tick;

    if (batteryRefresh())
        batteryPushSample();
}

// 充電の状態が変わってから（またはスリープから戻ってから）の記録に直線を当てはめ、
// 1 時間あたりの残量の変化を求める
static bool batteryComputeRate(s32 *q8PerHour, u32 *count, u32 *spanSec)
{
    if (g_sampleCount < BATTERY_RATE_MIN_SAMPLES)
        return false;

    u32 last = g_sampleCount - 1;
    u32 first = last;
    u8 charging = batteryGetSample(last)->flags & BATTERY_FLAG_CHARGING;

    while (first > 0 && (batteryGetSample(first)->flags & BATTERY_FLAG_GAP) == 0 &&
           (batteryGetSample(first - 1)->flags & BATTERY_FLAG_CHARGING) == charging)
        --first;

    u32 n = last - first + 1;
    if (n < BATTERY_RATE_MIN_SAMPLES)
        return false;

    u32 t0 = batteryGetSample(first)->timeSec;
    s64 sx = 0, sy = 0, sxx = 0, sxy = 0;

    for (u32 i = first; i <= last; ++i)
    {
        const BatterySample *s = batteryGetSample(i);
        s64 x = (s64)(s->timeSec - t0);
        s64 y = (s64)s->pctQ8;

        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
    }

    s64 den = (s64)n * sxx - sx * sx;
    if (den == 0)
        return false;

    *q8PerHour = (s32)(((s64)n * sxy - sx * sy) * 3600 / den);
    *count = n;
    *spanSec = batteryGetSample(last)->timeSec - t0;
    return true;
}

// ---------------------------------------------------------------- 書式

static void batteryFormatDuration(char *out, u32 seconds)
{
    u32 h = seconds / 3600;
    u32 m = (seconds / 60) % 60;

    if (h >= 100)
        sprintf(out, "> 99h");
    else if (h > 0)
        sprintf(out, "%luh %02lum", h, m);
    else
        sprintf(out, "%lum %02lus", m, seconds % 60);
}

static void batteryFormatPercent(char *out, u32 pctQ8)
{
    sprintf(out, "%lu.%02lu", pctQ8 / 256, (pctQ8 % 256) * 100 / 256);
}

static void batteryFormatSignedPercent(char *out, s32 pctQ8)
{
    u32 mag = (u32)(pctQ8 < 0 ? -pctQ8 : pctQ8);

    sprintf(out, "%s%lu.%02lu", pctQ8 < 0 ? "-" : "+", mag / 256, (mag % 256) * 100 / 256);
}

// 温度の単位は、メニューの右下の表示と同じにする
static int batteryTemperature(s8 celsius)
{
    return ForkCompat_IsFahrenheit() ? (9 * celsius + 2) / 5 + 32 : celsius;
}

static const char *batteryTemperatureUnit(void)
{
    return ForkCompat_IsFahrenheit() ? "\xF8""F" : "\xF8""C"; // CP437
}

// ---------------------------------------------------------------- CSV

static Result batteryExportCsv(void)
{
    char *buf = (char *)g_menuWorkBuf;  // 1 行は最大でも 40 バイトほどで、全部でも MENU_WORK_BUF_SIZE に収まる
    u32 len = (u32)sprintf(buf, "elapsed_s,percent,millivolts,celsius,charging,adapter\r\n");
    IFile file;
    u64 written = 0;
    Result res;

    for (u32 i = 0; i < g_sampleCount; ++i)
    {
        const BatterySample *s = batteryGetSample(i);
        char pct[16];

        batteryFormatPercent(pct, s->pctQ8);
        len += (u32)sprintf(buf + len, "%lu,%s,%lu,%d,%d,%d\r\n", s->timeSec, pct, (u32)s->milliVolts, (int)s->temperature,
                            (s->flags & BATTERY_FLAG_CHARGING) ? 1 : 0, (s->flags & BATTERY_FLAG_ADAPTER) ? 1 : 0);
    }

    res = IFile_Open(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""),
                     fsMakePath(PATH_ASCII, BATTERY_CSV_PATH), FS_OPEN_CREATE | FS_OPEN_WRITE);
    if (R_FAILED(res))
        return res;

    res = IFile_Write(&file, &written, buf, len, FS_WRITE_FLUSH);
    if (R_SUCCEEDED(res))
        res = written == len ? IFile_SetSize(&file, len) : -1;

    IFile_Close(&file);
    return res;
}

// ---------------------------------------------------------------- 画面

static u32 batteryDrawNow(u32 posY)
{
    char text[16];

    batteryFormatPercent(text, g_now.pctQ8);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("残量:         %s %%\n", "Charge:        %s %%\n"), text);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("電圧:         %lu.%02lu V\n", "Voltage:       %lu.%02lu V\n"),
                                    (u32)g_now.milliVolts / 1000, (u32)g_now.milliVolts % 1000 / 10);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("温度:         %d %s\n", "Temperature:   %d %s\n"),
                                    batteryTemperature(g_now.temperature), batteryTemperatureUnit());
    posY = Draw_DrawFormattedString(10, posY, g_charging ? COLOR_LIME : COLOR_WHITE, TR("充電:         %s\n", "Charging:      %s\n"),
                                    g_charging ? TR("している", "yes") : TR("していない", "no"));
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("アダプター:   %s\n", "Adapter:       %s\n"),
                                    g_adapter ? TR("あり", "plugged in") : TR("なし", "unplugged"));
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("本体の表示:   %lu / 5\n\n", "System level:  %lu / 5\n\n"), (u32)g_ptmLevel);

    if (g_mcuVersionRead)
        posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("MCU ファーム: %lu.%lu\n", "MCU firmware:  %lu.%lu\n"),
                                        (u32)g_mcuVersion[0] - 0x10, (u32)g_mcuVersion[1]);
    if (g_mcuInfoRead)
    {
        posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("電池メーカー: %lu\n", "Battery vendor: %lu\n"), (u32)g_mcuInfo[2]);
        posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("PMIC メーカー: %lu\n", "PMIC vendor:   %lu\n"), (u32)g_mcuInfo[1]);
    }

    return posY;
}

static u32 batteryDrawEstimates(u32 posY)
{
    char text[16];
    char text2[16];
    s32 rate = 0;
    u32 count = 0;
    u32 span = 0;

    if (!batteryComputeRate(&rate, &count, &span))
    {
        posY = Draw_DrawFormattedString(10, posY, COLOR_YELLOW,
                                        TR("記録を集めています（%lu 秒ごと、%lu 件必要）。\n\n",
                                           "Collecting data (every %lu s, %lu needed).\n\n"),
                                        (u32)BATTERY_SAMPLE_INTERVAL_S, (u32)BATTERY_RATE_MIN_SAMPLES);
    }
    else
    {
        u32 mag = (u32)(rate < 0 ? -rate : rate);

        batteryFormatSignedPercent(text, rate);
        posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("変化:         1 時間に %s %%\n", "Rate:          %s %%/h\n"), text);

        if (g_charging && rate > 0)
        {
            batteryFormatDuration(text, (u32)((u64)(BATTERY_PCT_MAX - g_now.pctQ8) * 3600 / mag));
            posY = Draw_DrawFormattedString(10, posY, COLOR_LIME, TR("満充電まで:   %s\n", "Until full:    %s\n"), text);
        }
        else if (!g_charging && rate < 0)
        {
            u32 above10 = g_now.pctQ8 > BATTERY_PCT_MAX / 10 ? g_now.pctQ8 - BATTERY_PCT_MAX / 10 : 0;

            batteryFormatDuration(text, (u32)((u64)g_now.pctQ8 * 3600 / mag));
            batteryFormatDuration(text2, (u32)((u64)above10 * 3600 / mag));
            posY = Draw_DrawFormattedString(10, posY, COLOR_LIME, TR("残り時間:     %s\n", "Until empty:   %s\n"), text);
            posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("10%% まで:     %s\n", "Until 10%%:     %s\n"), text2);
        }
        else
            posY = Draw_DrawString(10, posY, COLOR_YELLOW, TR("残り時間:     まだ分かりません\n", "Remaining:     not clear yet\n"));

        batteryFormatDuration(text, span);
        posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("もとの記録:   %s、%lu 件\n\n", "Based on:      %s, %lu samples\n\n"), text, count);
    }

    batteryFormatDuration(text, batteryElapsedSec());
    batteryFormatSignedPercent(text2, (s32)g_now.pctQ8 - (s32)g_startPctQ8);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("記録の全体:   %s、%s %%\n", "Since reset:   %s, %s %%\n"), text, text2);

    batteryFormatDuration(text, batteryElapsedSec() - g_phaseStartSec);
    batteryFormatSignedPercent(text2, (s32)g_now.pctQ8 - (s32)g_phaseStartPctQ8);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, g_charging ? TR("充電の開始から: %s、%s %%\n", "Since plugged: %s, %s %%\n") :
                                                                        TR("充電の終了から: %s、%s %%\n", "On battery:    %s, %s %%\n"), text, text2);

    batteryFormatPercent(text, g_min.pctQ8);
    batteryFormatPercent(text2, g_max.pctQ8);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("残量の範囲:   %s - %s %%\n", "Charge range:  %s - %s %%\n"), text, text2);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("電圧の範囲:   %lu.%02lu - %lu.%02lu V\n", "Voltage range: %lu.%02lu - %lu.%02lu V\n"),
                                    (u32)g_min.milliVolts / 1000, (u32)g_min.milliVolts % 1000 / 10,
                                    (u32)g_max.milliVolts / 1000, (u32)g_max.milliVolts % 1000 / 10);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("温度の範囲:   %d - %d %s\n", "Temp. range:   %d - %d %s\n"),
                                    batteryTemperature(g_min.temperature), batteryTemperature(g_max.temperature), batteryTemperatureUnit());
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("充電の切替:   %lu 回\n", "Plug events:   %lu\n"), g_plugEvents);

    return posY;
}

static u32 batteryDrawHistory(u32 posY)
{
    char line[BATTERY_GRAPH_COLS + 1];
    u8 rows[BATTERY_GRAPH_COLS];
    char text[16];
    char text2[16];
    u32 n = g_sampleCount;

    if (n < 2)
        return Draw_DrawFormattedString(10, posY, COLOR_YELLOW,
                                        TR("記録を集めています（%lu 秒ごと、%lu 件必要）。\n\n",
                                           "Collecting data (every %lu s, %lu needed).\n\n"),
                                        (u32)BATTERY_SAMPLE_INTERVAL_S, 2UL);

    u32 cols = n < BATTERY_GRAPH_COLS ? n : BATTERY_GRAPH_COLS;
    u32 minY = BATTERY_PCT_MAX;
    u32 maxY = 0;

    for (u32 i = 0; i < n; ++i)
    {
        u32 v = batteryGetSample(i)->pctQ8;
        if (v < minY) minY = v;
        if (v > maxY) maxY = v;
    }

    // 変化が小さいときも、縦の幅は 1% より狭くしない
    if (maxY - minY < 256)
    {
        u32 mid = (minY + maxY) / 2;
        minY = mid > 128 ? mid - 128 : 0;
        if (minY > BATTERY_PCT_MAX - 256)
            minY = BATTERY_PCT_MAX - 256;
        maxY = minY + 256;
    }

    for (u32 c = 0; c < cols; ++c)
    {
        u32 v = batteryGetSample(c * (n - 1) / (cols - 1))->pctQ8;
        rows[c] = (u8)((maxY - v) * (BATTERY_GRAPH_ROWS - 1) / (maxY - minY));
    }

    batteryFormatPercent(text, maxY);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, "%s %%\n", text);

    for (u32 r = 0; r < BATTERY_GRAPH_ROWS; ++r)
    {
        for (u32 c = 0; c < cols; ++c)
            line[c] = rows[c] == r ? '#' : (rows[c] < r ? '.' : ' ');
        line[cols] = 0;
        posY = Draw_DrawFormattedString(10, posY, COLOR_LIME, "%s\n", line);
    }

    batteryFormatPercent(text, minY);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, "%s %%\n\n", text);

    batteryFormatDuration(text, batteryGetSample(n - 1)->timeSec - batteryGetSample(0)->timeSec);
    posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, TR("期間: %s（%lu 件、最大 %lu 件）\n", "Span: %s (%lu samples, up to %lu)\n"),
                                    text, n, (u32)BATTERY_HISTORY_SIZE);

    batteryFormatPercent(text, batteryGetSample(0)->pctQ8);
    batteryFormatPercent(text2, batteryGetSample(n - 1)->pctQ8);
    return Draw_DrawFormattedString(10, posY, COLOR_WHITE, "%s %% -> %s %%\n", text, text2);
}

void RosalinaMenu_BatteryInfo(void)
{
    static const char *const pageNames[] = { TR("現在", "Now"), TR("推定", "Estimates"), TR("履歴", "History") };
    const u32 pageCount = sizeof(pageNames) / sizeof(pageNames[0]);
    u32 page = 0;
    Result csvRes = 0;
    bool csvDone = false;

    ForkCompat_MenuEnter();

    do
    {
        Battery_Sample();
        bool ok = batteryRefresh();

        Draw_Lock();
        Draw_ClearFramebuffer();
        Draw_DrawFormattedString(10, 10, COLOR_TITLE, TR("バッテリー -- %s (%lu/%lu)", "Battery -- %s (%lu/%lu)"),
                                 pageNames[page], page + 1, pageCount);

        u32 posY = 30;

        if (!ok)
            posY = Draw_DrawString(10, posY, COLOR_RED, TR("バッテリーの状態を読めませんでした。\n", "Could not read the battery status.\n"));
        else if (page == 0)
            posY = batteryDrawNow(posY);
        else if (page == 1)
            posY = batteryDrawEstimates(posY);
        else
            posY = batteryDrawHistory(posY);

        if (csvDone && R_SUCCEEDED(csvRes))
            Draw_DrawString(10, posY + SPACING_Y, COLOR_LIME, TR(BATTERY_CSV_PATH " に保存しました。", "Saved to " BATTERY_CSV_PATH "."));
        else if (csvDone)
            Draw_DrawFormattedString(10, posY + SPACING_Y, COLOR_RED, Lang(STR_OPERATION_FAILED_0X), csvRes);

        Draw_DrawString(10, 220, COLOR_TITLE, TR("左右: ページ  X: 記録を消す  Y: CSV  B: 戻る", "Left/Right: page  X: reset  Y: CSV  B: back"));
        Draw_FlushFramebuffer();
        Draw_Unlock();

        u32 pressed = waitInputWithTimeout(1000);

        if (pressed & KEY_B)
            break;
        if (pressed & (KEY_R | KEY_RIGHT))
        {
            page = (page + 1) % pageCount;
            csvDone = false;
        }
        else if (pressed & (KEY_L | KEY_LEFT))
        {
            page = (page + pageCount - 1) % pageCount;
            csvDone = false;
        }
        else if (pressed & KEY_X)
        {
            batteryResetStats();
            g_attempted = false;
            csvDone = false;
        }
        else if (pressed & KEY_Y)
        {
            csvRes = batteryExportCsv();
            csvDone = true;
        }
    }
    while (!menuShouldExit);

    ForkCompat_MenuLeave();
}
