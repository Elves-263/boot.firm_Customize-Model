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

// 破壊 3gx チェッカー。3gx を読み込む前に調べ（判定は plugin_analyze.c）、壊す動きがあれば使うかどうかを尋ねる。
// 「使う」を選んだものは /luma/plugins/.approved3gx に記録し、次からは尋ねない

#include <3ds.h>
#include "fork_compat.h"
#include "plugin_check.h"
#include "plugin_analyze.h"
#include "menus/lang.h"
#include "draw.h"
#include "fmt.h"
#include "ifile.h"
#include "memory.h"
#include "menu.h"
#include "utils.h"

#define APPROVED_PATH       "/luma/plugins/.approved3gx"
#define APPROVED_CACHE_SIZE 32
#define TITLE_ID_HIGH       0x00040000ULL   // 3DS のタイトル ID の上の 32 ビット（ふつうのソフト）

static u64              g_approvedHashes[APPROVED_CACHE_SIZE];
static u32              g_approvedCount;
static bool             g_approvedLoaded;

static PluginAnalysis   g_analysis;

typedef struct ActionText
{
    const char *text;
    const char *shortText;  // 場所の一覧に出すもの（9 字まで）
} ActionText;

static const ActionText g_actionTexts[PLUGIN_ACTION_COUNT] =
{
    [PLUGIN_ACTION_DELETE_FILE]        = { TR("ファイルを消す", "Deletes a file"), "del file" },
    [PLUGIN_ACTION_DELETE_DIR]         = { TR("フォルダを消す", "Deletes a folder"), "del dir" },
    [PLUGIN_ACTION_DELETE_TREE]        = { TR("フォルダを中身ごと消す", "Deletes a folder and its contents"), "del all" },
    [PLUGIN_ACTION_RENAME]             = { TR("名前を変える", "Renames"), "rename" },
    [PLUGIN_ACTION_OVERWRITE]          = { TR("書きかえる", "Overwrites"), "overwrite" },
    [PLUGIN_ACTION_WIPE_SD]            = { TR("SD カードの中身を全部消す", "Deletes everything on the SD card"), "del all" },
    [PLUGIN_ACTION_WIPE_SD_LIST]       = { TR("SD カードの中身を一覧にして消す", "Lists the SD card and deletes the items"), "del items" },
    [PLUGIN_ACTION_NAND_DELETE]        = { TR("本体の中（NAND）を開いて消す", "Opens the NAND and deletes"), "NAND del" },
    [PLUGIN_ACTION_NAND_OPEN]          = { TR("本体の中（NAND）を開く", "Opens the NAND"), "NAND open" },
    [PLUGIN_ACTION_DELETE_SD_TITLES]   = { TR("SD カードの Nintendo 3DS フォルダを全部消す", "Deletes the whole Nintendo 3DS folder"), "SD titles" },
    [PLUGIN_ACTION_DELETE_EXTDATA_ALL] = { TR("本体の追加データを全部消す", "Deletes all the extra data in the NAND"), "extdata" },
    [PLUGIN_ACTION_FORMAT_CTRNAND]     = { TR("本体の保存領域を初期化する", "Formats the system storage"), "format" },
    [PLUGIN_ACTION_DELETE_SYSTEM_DATA] = { TR("本体のシステムデータを消す", "Deletes the system data"), "sys data" },
    [PLUGIN_ACTION_DELETE_EXTDATA]     = { TR("追加データを消す", "Deletes extra data"), "extdata" },
    [PLUGIN_ACTION_FORMAT_SAVE]        = { TR("セーブデータを初期化する", "Formats the save data"), "save data" },
    [PLUGIN_ACTION_DELETE_TITLE]       = { TR("インストール済みのソフトを消す", "Deletes an installed title"), "title" },
    [PLUGIN_ACTION_DELETE_TITLES]      = { TR("インストール済みのソフトをまとめて消す", "Deletes installed titles"), "titles" },
    [PLUGIN_ACTION_RESET_CONFIG]       = { TR("本体の設定を初期化する", "Resets the system settings"), "config" },
    [PLUGIN_ACTION_MENTION]            = { TR("名前だけある（消す動きは見つからない）", "Only has the name (does not seem to delete it)"), "name only" },
};

static const char *const g_certaintyTexts[] =
{
    [PLUGIN_CERTAINTY_SURE]  = "",
    [PLUGIN_CERTAINTY_LIST]  = TR("（一覧にして順に）", " (from a list)"),
    [PLUGIN_CERTAINTY_MAYBE] = TR("かもしれない", " (maybe)"),
};

static void LoadApprovals(void)
{
    IFile   f;
    u64     total = 0;

    g_approvedLoaded = true;

    if (R_SUCCEEDED(IFile_Open(&f, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, APPROVED_PATH), FS_OPEN_READ)))
    {
        if (R_FAILED(IFile_Read(&f, &total, g_approvedHashes, sizeof(g_approvedHashes))))
            total = 0;
        IFile_Close(&f);
    }

    g_approvedCount = (u32)total / sizeof(u64);
}

static void SaveApprovals(void)
{
    IFile   f;
    u64     total;
    u32     size = g_approvedCount * sizeof(u64);

    if (R_SUCCEEDED(IFile_Open(&f, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, APPROVED_PATH), FS_OPEN_CREATE | FS_OPEN_WRITE)))
    {
        IFile_Write(&f, &total, g_approvedHashes, size, FS_WRITE_FLUSH);
        IFile_SetSize(&f, size);
        IFile_Close(&f);
    }
}

static bool IsHashApproved(u64 hash)
{
    if (!g_approvedLoaded)
        LoadApprovals();

    for (u32 i = 0; i < g_approvedCount; ++i)
        if (g_approvedHashes[i] == hash)
            return true;

    return false;
}

static void RememberApproval(u64 hash)
{
    if (IsHashApproved(hash))
        return;

    if (g_approvedCount < APPROVED_CACHE_SIZE)
        g_approvedHashes[g_approvedCount++] = hash;
    else
    {
        for (u32 i = 1; i < APPROVED_CACHE_SIZE; ++i)
            g_approvedHashes[i - 1] = g_approvedHashes[i];

        g_approvedHashes[APPROVED_CACHE_SIZE - 1] = hash;
    }

    SaveApprovals();
}

static u64 HashBytes(const u8 *data, u32 size)
{
    u64 hash = 0xCBF29CE484222325ULL;

    for (u32 i = 0; i < size; ++i)
    {
        hash ^= data[i];
        hash *= 0x100000001B3ULL;
    }
    return hash;
}

// 3gx の中で、調べるところの大きさ（ファイルが途中で切れていれば、あるところまで）
static u32 GetBodySize(const PluginCheckInput *in, u64 fileSize)
{
    u32 size = in->size;

    if (in->codeOffset >= fileSize)
        return 0;
    if (size > fileSize - in->codeOffset)
        size = (u32)(fileSize - in->codeOffset);
    return size < PLUGIN_ANALYZE_MAX_IMAGE ? size : PLUGIN_ANALYZE_MAX_IMAGE;
}

static u32 AlignUp8(u32 size)
{
    return (size + 7) & ~7;
}

u32 PluginCheck_BufferSize(const PluginCheckInput *in, u64 fileSize)
{
    u32 size = GetBodySize(in, fileSize);
    return AlignUp8(size) + PluginAnalyze_WorkSize(size);
}

static bool ReadAt(IFile *plugin, u32 offset, void *dst, u32 size)
{
    u64 total;

    plugin->pos = offset;
    return R_SUCCEEDED(IFile_Read(plugin, &total, dst, size)) && total == size;
}

// 3gx を読んで調べる。結果は g_analysis に入れる。最後まで調べられなければ false。
// 前に「使う」を選んだものなら、調べずに isApproved を true にする
static bool Analyze(IFile *plugin, u64 fileSize, const PluginCheckInput *in, u8 *buffer, u32 bufferSize, u64 *hash, bool *isApproved)
{
    u32                 loadFunc[PLUGIN_ANALYZE_LOAD_FUNC];
    PluginAnalyzeInput  input;
    u32                 size = GetBodySize(in, fileSize);
    u32                 used = AlignUp8(size);

    memset(&g_analysis, 0, sizeof(g_analysis));
    if (buffer == NULL || size == 0 || used > bufferSize || !ReadAt(plugin, in->codeOffset, buffer, size))
        return false;

    *hash = HashBytes(buffer, size);
    if (size == in->size && IsHashApproved(*hash))
    {
        *isApproved = true;
        return true;
    }

    memset(&input, 0, sizeof(input));
    input.data = buffer;
    input.size = size;
    input.codeOffset = in->codeOffset;
    input.hasCodeSize = in->hasCodeSize;
    input.codeSize = in->codeSize;
    input.hasTitleId = in->hasTitleId;
    input.titleId = TITLE_ID_HIGH << 32 | in->lowTitleId;
    input.loadFunc = loadFunc;
    if (in->hasLoadFunc && ReadAt(plugin, in->loadFuncOffset, loadFunc, sizeof(loadFunc)))
        input.loadFuncCount = PLUGIN_ANALYZE_LOAD_FUNC;

    PluginAnalyze(&input, buffer + used, bufferSize - used, &g_analysis);
    return size == in->size && !g_analysis.incomplete;
}

static bool IsSameGroup(const PluginFinding *x, const PluginFinding *y)
{
    return x->action == y->action && x->certainty == y->certainty;
}

// 見つかった動きを、同じ動きごとにまとめて表示する
static void DrawFindings(u32 posY)
{
    char paths[161];

    for (u32 i = 0; i < g_analysis.findingCount; ++i)
    {
        const PluginFinding *f = &g_analysis.findings[i];
        bool                 isShown = false;

        for (u32 k = 0; k < i && !isShown; ++k)
            isShown = IsSameGroup(&g_analysis.findings[k], f);
        if (isShown)
            continue;
        if (posY > 128)
        {
            Draw_DrawString(30, posY, COLOR_WHITE, "...");
            return;
        }

        posY = Draw_DrawFormattedString(30, posY, COLOR_WHITE, "%s%s", g_actionTexts[f->action].text,
                                        g_certaintyTexts[f->certainty]) + SPACING_Y;

        paths[0] = 0;
        for (u32 k = i; k < g_analysis.findingCount; ++k)
        {
            const PluginFinding *g = &g_analysis.findings[k];
            bool                 isListed = g->path[0] == 0 || !IsSameGroup(g, f);

            for (u32 n = i; n < k && !isListed; ++n)
                isListed = IsSameGroup(&g_analysis.findings[n], f) && strcmp(g_analysis.findings[n].path, g->path) == 0;
            if (isListed)
                continue;
            if ((u32)(strlen(paths) + strlen(g->path) + 7) > (u32)sizeof(paths))
            {
                strcat(paths, ", ...");
                break;
            }
            if (paths[0] != 0)
                strcat(paths, ", ");
            strcat(paths, g->path);
        }
        if (paths[0] != 0)
            posY = Draw_DrawString(42, posY, COLOR_YELLOW, paths) + SPACING_Y;
    }
}

static void DrawWarning(bool isIncomplete)
{
    u32 risk = g_analysis.risk;
    u32 posY;

    Draw_DrawString(10, 10, COLOR_RED, TR("--- 警告 ---", "--- WARNING ---"));
    posY = Draw_DrawString(30, 30, COLOR_WHITE, isIncomplete
        ? TR("この 3gx は最後まで検査できません", "This 3gx could not be fully checked")
        : TR("この 3gx は破壊的かもしれません", "This 3gx may be destructive")) + SPACING_Y;

    if (risk != 0)
        posY = Draw_DrawFormattedString(30, posY, COLOR_WHITE, Lang(STR_RISK), (unsigned)risk,
                                        Lang(risk <= 20 ? STR_LITTLE_DANGEROUS : risk <= 40 ? STR_MODERATELY_DANGEROUS : STR_VERY_DANGEROUS)) + SPACING_Y;
    if (g_analysis.packedPercent != 0)
        posY = Draw_DrawFormattedString(30, posY, COLOR_WHITE,
                                        TR("コードの %lu%% は暗号化か圧縮で読めません", "%lu%% of the code is packed (not readable)"),
                                        g_analysis.packedPercent) + SPACING_Y;

    DrawFindings(posY + 5);

    if (g_analysis.findingCount != 0)
        Draw_DrawString(10, 194, COLOR_WHITE, TR("X: 場所を表示", "X: show the locations"));
    Draw_DrawString(10, 205, COLOR_WHITE, TR("A: そのまま使う", "A: use it anyway"));
    Draw_DrawString(10, 216, COLOR_WHITE, TR("B: 使わない", "B: do not use it"));
}

static void DrawLocations(void)
{
    u32 posY = 30;

    Draw_DrawString(10, 10, COLOR_TITLE, Lang(STR_MATCHED_LOCATIONS));

    for (u32 i = 0; i < g_analysis.findingCount && posY < 190; ++i)
    {
        const PluginFinding *f = &g_analysis.findings[i];

        posY = Draw_DrawFormattedString(10, posY, COLOR_WHITE, "%08lx %-9s %s", f->offset,
                                        g_actionTexts[f->action].shortText, f->path) + SPACING_Y;
    }

    Draw_DrawString(10, 216, COLOR_WHITE, Lang(STR_X_BACK_TO_THE_WARNING));
}

bool PluginCheck_Ask(IFile *plugin, u64 fileSize, const PluginCheckInput *in, void *buffer, u32 bufferSize)
{
    u64     savedPos = plugin->pos;
    u64     hash = 0;
    u32     keys;
    bool    isApproved = false;
    bool    showsLocations = false;
    bool    isComplete = Analyze(plugin, fileSize, in, (u8 *)buffer, bufferSize, &hash, &isApproved);

    plugin->pos = savedPos;

    if (isApproved || (isComplete && g_analysis.risk == 0))
        return true;

    if (!menuEnterWhenClosed())
        return false;

    do
    {
        Draw_Lock();
        Draw_ClearFramebuffer();

        if (showsLocations)
            DrawLocations();
        else
            DrawWarning(!isComplete);

        Draw_FlushFramebuffer();
        Draw_Unlock();

        keys = waitInput();

        if ((keys & KEY_X) && g_analysis.findingCount != 0)
            showsLocations = !showsLocations;
    }
    while (!(keys & (KEY_A | KEY_B)) && !menuShouldExit);

    bool isAllowed = !menuShouldExit && !(keys & KEY_B);

    if (isAllowed && isComplete)
        RememberApproval(hash);

    menuLeave();
    return isAllowed;
}
