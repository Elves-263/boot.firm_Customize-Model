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

#pragma once

#include <3ds/types.h>

// 3gx の中のコードを読み（動かさない）、SD カードや本体を壊す動きがあるかを調べる。
// AVALON_BOT の cogs/analyze.py と同じ判定。変えるときは、両方を一緒に変える

#define PLUGIN_ANALYZE_MAX_IMAGE    (10 << 20)  // プラグインに使えるメモリのいちばん大きい値
#define PLUGIN_ANALYZE_FINDINGS     24          // 結果に入れる数（危険度は、入りきらない分も足す）
#define PLUGIN_ANALYZE_PATH_SIZE    40
#define PLUGIN_ANALYZE_LOAD_FUNC    32          // 読み込むときに動く関数の、いちばん長い命令の数

// 見つかった動き
enum
{
    PLUGIN_ACTION_DELETE_FILE = 0,
    PLUGIN_ACTION_DELETE_DIR,
    PLUGIN_ACTION_DELETE_TREE,
    PLUGIN_ACTION_RENAME,
    PLUGIN_ACTION_OVERWRITE,
    PLUGIN_ACTION_WIPE_SD,              // SD カードの中身を全部消す
    PLUGIN_ACTION_WIPE_SD_LIST,         // SD カードの中身を一覧にして消す
    PLUGIN_ACTION_NAND_DELETE,
    PLUGIN_ACTION_NAND_OPEN,
    PLUGIN_ACTION_DELETE_SD_TITLES,     // ここから下は、呼んでいるだけで危ない命令
    PLUGIN_ACTION_DELETE_EXTDATA_ALL,
    PLUGIN_ACTION_FORMAT_CTRNAND,
    PLUGIN_ACTION_DELETE_SYSTEM_DATA,
    PLUGIN_ACTION_DELETE_EXTDATA,
    PLUGIN_ACTION_FORMAT_SAVE,
    PLUGIN_ACTION_DELETE_TITLE,
    PLUGIN_ACTION_DELETE_TITLES,
    PLUGIN_ACTION_RESET_CONFIG,
    PLUGIN_ACTION_MENTION,              // 名前だけある（消す動きは見つからない）
    PLUGIN_ACTION_COUNT
};

// 動きの確かさ
enum
{
    PLUGIN_CERTAINTY_SURE = 0,
    PLUGIN_CERTAINTY_LIST,              // 一覧にして順に
    PLUGIN_CERTAINTY_MAYBE,             // 渡しているかは分からない
};

typedef struct PluginFinding
{
    u8      weight;
    u8      action;
    u8      certainty;
    u32     offset;                             // 3gx の中の位置
    char    path[PLUGIN_ANALYZE_PATH_SIZE];     // パスを使わないものは ""
} PluginFinding;

typedef struct PluginAnalysis
{
    u32             risk;           // 0〜100
    u32             packedPercent;  // コードのうち、暗号化か圧縮されていて読めない割合（0 なら全部読めた）
    bool            incomplete;     // 数が多すぎるか、作業用メモリが足りなくて、最後まで調べられなかった
    u32             findingCount;
    PluginFinding   findings[PLUGIN_ANALYZE_FINDINGS];
} PluginAnalysis;

typedef struct PluginAnalyzeInput
{
    const u8   *data;               // 3gx のコード・読み出し専用データ・データ（4 バイトにそろえた場所）
    u32         size;
    u32         codeOffset;         // data の先頭の、3gx の中の位置
    bool        hasCodeSize;        // コードの大きさが分かるか（v9.1 の形は区切りが無い）
    u32         codeSize;
    bool        hasTitleId;         // 対応するゲームが 1 つに決まっているか
    u64         titleId;
    const u32  *loadFunc;           // 読み込むときに動く関数の命令
    u32         loadFuncCount;
} PluginAnalyzeInput;

// size バイトのコードを調べるのに要る作業用メモリの大きさ
u32     PluginAnalyze_WorkSize(u32 size);

// work は 8 バイトにそろえた場所
void    PluginAnalyze(const PluginAnalyzeInput *in, void *work, u32 workSize, PluginAnalysis *out);
