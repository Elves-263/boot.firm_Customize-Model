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
#include "ifile.h"

// 3gx のヘッダーから取ったもの（場所はどれも 3gx の中の位置）
typedef struct PluginCheckInput
{
    u32     codeOffset;
    u32     size;               // コード・読み出し専用データ・データの合計
    bool    hasCodeSize;        // コードの大きさが分かるか（v9.1 の形は区切りが無い）
    u32     codeSize;
    bool    hasTitleId;         // 対応するゲームが 1 つに決まっているか
    u32     lowTitleId;
    bool    hasLoadFunc;        // 読み込むときに動く関数があるか
    u32     loadFuncOffset;
} PluginCheckInput;

// 調べるのに要るメモリの大きさ
u32     PluginCheck_BufferSize(const PluginCheckInput *in, u64 fileSize);

// 壊す動きがあるかを調べ、あれば使うかどうかを尋ねる。使ってよければ true。
// buffer は 8 バイトにそろえた場所（NULL か、足りなければ「調べられなかった」として尋ねる）。中身は書きかえる
bool    PluginCheck_Ask(IFile *plugin, u64 fileSize, const PluginCheckInput *in, void *buffer, u32 bufferSize);
