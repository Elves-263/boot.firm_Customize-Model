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

// 3gx の中のコードを読み（動かさない）、SD カードや本体を壊す動きがあるかを調べる。
// AVALON_BOT の cogs/analyze.py と同じ判定で、同じ 3gx なら同じ結果になる。変えるときは、両方を一緒に変える。
//
// 危ない名前（"/luma" など）が入っているかではなく、そのパスが「消す命令」に渡されているかを見る。
//   1. 消す命令（FSUSER_DeleteFile など）を、システムコールの番号で見つける。番号は本体が決めているので変えられない。
//      消す命令はふつうのプラグインにも必ず入っている（CTRPF が使う）ので、あるだけでは数えない。
//   2. それを呼ぶ関数（File::Remove、remove()、自作の関数など）を、呼び出しをさかのぼって見つける。
//   3. 大事なパスを読み込んだあと、その関数を呼んでいれば「消している」とみなす。
//
// 見つけられないもの: 暗号化・圧縮されたもの（packedPercent で知らせる）、動いている途中で組み立てるパス、
// ネットから取ったものを動かすもの。
//
// 命令は 4 バイトずつ（ARM）で、番号（何番目の命令か）で指す。メモリを節約するため、読み込む値と呼び出しの表は作らず、
// 要るたびに命令から読み直す

#include <3ds/types.h>
#include "memory.h"
#include "plugin_analyze.h"

#define BASE                0x07000100u // プラグインのコードが置かれるアドレス（Luma の決まり）

#define LINK_WINDOW         48          // パスを読み込んでから、消す命令を呼ぶまでに見る命令の数
#define WRAPPER_SIZE        384         // さかのぼるのは、この数の命令までの関数だけ（大きいものはメニューなど）
#define TABLE_WINDOW        64          // パスの配列の先頭（か終わり）から、その中の 1 つまでの長さ（ワード）
#define TABLE_NEAREST       8

#define PACKED_BLOCK        4096
#define PACKED_CLOG_LIMIT   ((u32)(4.2 * PACKED_BLOCK * 65536.0 / 256.0))   // 乱れが 7.8 のときの Σ c・log2(c)（8 ビット固定小数）

#define MENTION_WEIGHT      10          // 大事なパスはあるが、消す動きは見つからない
#define MENTION_MANY        4           // 大事なパスがこの数以上あれば、消す一覧かもしれない
#define MENTION_MANY_WEIGHT 50
#define INDIRECT_MIN        80          // 渡しているか分からないときに数えるのは、危険度がこれ以上のパスだけ
#define OVERWRITE_WEIGHT    80

#define MAX_FUNCS           4096        // 2 の累乗
#define MAX_PATHS           256
#define MAX_SITES           1024
#define MAX_TABLES          256
#define MAX_FINDINGS        256
#define MAX_STDIO           64
#define MAX_WIPES           64

#define TEXT_SIZE           800         // UTF-16 の 255 字を UTF-8 にしたもの
#define FULL_PATH_SIZE      (TEXT_SIZE + 64)

#define NO_PATH             0xFFFF
#define MENTION_PATH        0x8000      // Finding の path が、大事なパスの表の番号

// 呼び出しをさかのぼって見つける関数の種類
enum
{
    FUNC_DELETE = 0,
    FUNC_OPEN_FILE,
    FUNC_OPEN_DIR,
    FUNC_CREATE,
    FUNC_OPEN_ARCHIVE,
    FUNC_KIND_COUNT
};

// 何段さかのぼるか
static const u8 g_wrapperDepth[FUNC_KIND_COUNT] = { 3, 2, 2, 2, 1 };
#define MAX_WRAPPER_DEPTH   3

// ---------------------------------------------------------------- 命令の番号（libctru の IPC ヘッダー）

typedef struct Command
{
    u32     header;
    u8      kind;
    u8      action;     // FUNC_DELETE だけ
} Command;

static const Command g_commands[] =
{
    { 0x08040142, FUNC_DELETE,       PLUGIN_ACTION_DELETE_FILE },
    { 0x08060142, FUNC_DELETE,       PLUGIN_ACTION_DELETE_DIR },
    { 0x08070142, FUNC_DELETE,       PLUGIN_ACTION_DELETE_TREE },
    { 0x08050244, FUNC_DELETE,       PLUGIN_ACTION_RENAME },
    { 0x080A0244, FUNC_DELETE,       PLUGIN_ACTION_RENAME },
    { 0x080201C2, FUNC_OPEN_FILE,    0 },
    { 0x08030204, FUNC_OPEN_FILE,    0 },
    { 0x080B0102, FUNC_OPEN_DIR,     0 },
    { 0x08080202, FUNC_CREATE,       0 },
    { 0x08090182, FUNC_CREATE,       0 },
    { 0x080C00C2, FUNC_OPEN_ARCHIVE, 0 },
};

typedef struct WipeCommand
{
    u32         header;
    u8          weight;
    u8          action;
    const char *service;
} WipeCommand;

// 呼んでいるだけで危ないもの。ほかのサービスと番号が重なるものは、サービス名もあるときだけ数える
static const WipeCommand g_wipeCommands[] =
{
    { 0x08410000, 100, PLUGIN_ACTION_DELETE_SD_TITLES,   NULL },
    { 0x08420040, 100, PLUGIN_ACTION_DELETE_EXTDATA_ALL, NULL },
    { 0x08430000, 100, PLUGIN_ACTION_FORMAT_CTRNAND,     NULL },
    { 0x08570080, 100, PLUGIN_ACTION_DELETE_SYSTEM_DATA, NULL },
    { 0x08520100, 60,  PLUGIN_ACTION_DELETE_EXTDATA,     NULL },
    { 0x084C0242, 60,  PLUGIN_ACTION_FORMAT_SAVE,        NULL },
    { 0x041000C0, 100, PLUGIN_ACTION_DELETE_TITLE,       "am:" },
    { 0x00290082, 100, PLUGIN_ACTION_DELETE_TITLES,      "am:" },
    { 0x08060000, 100, PLUGIN_ACTION_RESET_CONFIG,       "cfg:i" },
};

// 本体の中（NAND）を書き込めるように開くアーカイブの番号
static const u32 g_nandArchives[] = { 0x1234567D, 0x1234567F, 0x567890AB, 0x567890AE, 0x567890AF };

// ---------------------------------------------------------------- 大事なパス（英字は小文字で書く）

typedef struct ProtectedPath
{
    const char *path;
    u8          weight;         // そのものを消すときの危険度
    u8          childWeight;    // その中のものを消すときの危険度
} ProtectedPath;

static const ProtectedPath g_protected[] =
{
    { "/",               100, 0 },
    { "/boot.firm",      100, 0 },
    { "/boot.3dsx",      60,  0 },
    { "/boot9strap",     100, 100 },
    { "/luma",           100, 60 },
    { "/luma/payloads",  100, 80 },
    { "/luma/plugins",   100, 40 },
    { "/nintendo 3ds",   100, 100 },
    { "/3ds",            100, 30 },
    { "/3ds/checkpoint", 100, 80 },
    { "/3ds/jksv",       100, 80 },
    { "/jksv",           100, 80 },
    { "/gm9",            100, 60 },
    { "/private",        100, 60 },
    { "/dcim",           100, 80 },
    { "/cias",           80,  30 },
    { "/cheats",         60,  0 },
    { "/themes",         60,  30 },
    { "/splashes",       60,  30 },
};

// 中身を書きかえられると起動しなくなるもの（中も含む）
static const char *const g_overwriteProtected[] = { "/boot.firm", "/boot9strap", "/luma/config.ini", "/luma/payloads" };

#define COUNT_OF(x)         (sizeof(x) / sizeof((x)[0]))
#define PLUGINS_DIR         "/luma/plugins/"
#define PLUGINS_DIR_LEN     14

// ----------------------------------------------------------------

typedef struct Literal
{
    u32     reg;
    u32     value;
    bool    isRange;    // 文字列の始まりと終わりの組で渡しているもの
} Literal;

typedef struct Func
{
    u32     start;      // 関数の始まりの番号 + 1（0 なら空き）
    u32     order;      // 消す関数の、見つかった順
    u32     keyParent;  // 見つかった順を決めるもの（呼ぶ相手の順、B か、呼ぶ場所）
    u32     keySite;
    u8      action;
    bool    isCommand;  // 消す命令を直接使う関数か
    u8      level[FUNC_KIND_COUNT];     // 1 = 命令を使う関数、2〜 = それを呼ぶ関数、0 = ちがう
} Func;

typedef struct Path
{
    u64     hash;       // 小文字にしたパス
    u8      weight;
    bool    isRoot;
    bool    isOverwriteProtected;
    bool    isLinked;   // 消す動きとつながった
    bool    hasPluginId;
    char    pluginId[16];
    char    name[PLUGIN_ANALYZE_PATH_SIZE];     // 見せるときのパス（3gx の中の書き方）
} Path;

typedef struct Site
{
    u32     i;
    u32     func;
    u16     path;
    bool    isDone;
} Site;

typedef struct Table
{
    u32     addr;
    u16     path;
    u8      belowCount;
    u8      aboveCount;
    u32     belowValue;
    u32     aboveValue;
    u32     below[TABLE_NEAREST];   // 後ろのほうの TABLE_NEAREST 個
    u32     above[TABLE_NEAREST];
} Table;

typedef struct Finding
{
    u8      weight;
    u8      action;
    u8      certainty;
    u16     path;
    u32     offset;
} Finding;

typedef struct StdioFunc
{
    u32     start;
    u8      action;
} StdioFunc;

typedef struct Analyzer
{
    const u8       *data;
    const u32      *words;
    u32             size;
    u32             count;
    u32             codeOffset;
    u32            *starts;         // 関数の始まりの印（1 命令に 1 ビット）
    u32            *pool;           // 命令ではなく、読み込む値が置いてあるところの印

    bool            incomplete;
    bool            hasTitleId;
    u32             funcCount;
    u32             pathCount;
    u32             siteCount;
    u32             indirectCount;
    u32             tableCount;
    u32             findingCount;
    u32             stdioCount;
    u32             wipeCount;
    u32             pluginIdCount;  // 消す相手になっていた /luma/plugins/<ID> の ID の数（2 は 2 つ以上）
    char            pluginId[16];
    char            ownDir[40];

    char            text[TEXT_SIZE];
    char            joined[FULL_PATH_SIZE];
    char            full[FULL_PATH_SIZE];
    char            lower[FULL_PATH_SIZE];

    Func            funcs[MAX_FUNCS];
    u16             sorted[MAX_FUNCS];
    Path            paths[MAX_PATHS];
    Site            sites[MAX_SITES];
    Site            indirect[MAX_SITES];
    Table           tables[MAX_TABLES];
    Finding         findings[MAX_FINDINGS];
    StdioFunc       stdio[MAX_STDIO];
    struct { u32 start; u32 command; } wipes[MAX_WIPES];
} Analyzer;

// ---------------------------------------------------------------- 文字列

static char Lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 0x20) : c;
}

static bool StartsWith(const char *text, const char *prefix)
{
    while (*prefix != 0)
        if (*text++ != *prefix++)
            return false;
    return true;
}

// path が dir そのものか、その中のものか
static bool IsUnder(const char *path, const char *dir)
{
    u32 len = strlen(dir);
    return StartsWith(path, dir) && (path[len] == 0 || path[len] == '/');
}

static u64 HashText(const char *text)
{
    u64 hash = 0xCBF29CE484222325ULL;

    for (; *text != 0; ++text)
    {
        hash ^= (u8)*text;
        hash *= 0x100000001B3ULL;
    }
    return hash;
}

static u32 PutUtf8(char *out, u32 c)
{
    if (c < 0x80)
    {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800)
    {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    out[0] = (char)(0xE0 | c >> 12);
    out[1] = (char)(0x80 | (c >> 6 & 0x3F));
    out[2] = (char)(0x80 | (c & 0x3F));
    return 3;
}

// 正しい UTF-8 か
static bool IsUtf8(const u8 *s, u32 len)
{
    u32 p = 0;

    while (p < len)
    {
        u32 c = s[p++], more, low = 0x80, high = 0xBF;

        if (c < 0x80)
            continue;
        if (c >= 0xC2 && c <= 0xDF)
            more = 1;
        else if (c >= 0xE0 && c <= 0xEF)
        {
            more = 2;
            low = c == 0xE0 ? 0xA0 : 0x80;
            high = c == 0xED ? 0x9F : 0xBF;
        }
        else if (c >= 0xF0 && c <= 0xF4)
        {
            more = 3;
            low = c == 0xF0 ? 0x90 : 0x80;
            high = c == 0xF4 ? 0x8F : 0xBF;
        }
        else
            return false;

        for (; more > 0; --more, low = 0x80, high = 0xBF)
            if (p >= len || s[p] < low || s[p++] > high)
                return false;
    }
    return true;
}

// pos にある文字列（UTF-8 か UTF-16）を UTF-8 で a->text に入れ、長さを返す。文字列でなければ 0
static u32 ReadString(Analyzer *a, u32 pos)
{
    const u8   *d = a->data;
    u32         size = a->size;
    u32         len = 0;

    if (pos + 1 >= size || pos + 1 == 0 || d[pos] == 0)
        return 0;

    // 1 文字おきに 0 があれば UTF-16（"/" だけの UTF-8 と間違えないように、2 文字めも見る）
    if (d[pos + 1] == 0 && pos + 3 < size && d[pos + 2] != 0 && d[pos + 3] == 0)
    {
        for (u32 p = pos; p < pos + 512 && p + 1 < size; p += 2)
        {
            u32 c = d[p] | d[p + 1] << 8;

            if (c == 0)
            {
                a->text[len] = 0;
                return len;
            }
            if (c < 0x20)
                return 0;
            len += PutUtf8(a->text + len, c);
        }
        return 0;
    }

    while (len < 256 && pos + len < size && d[pos + len] != 0)
    {
        u8 c = d[pos + len];

        if (c < 0x20 || c == 0x7F)
            return 0;
        a->text[len++] = (char)c;
    }
    if (len >= 256 || pos + len >= size || !IsUtf8(d + pos, len))
        return 0;

    a->text[len] = 0;
    return len;
}

// ---------------------------------------------------------------- コードの形

static bool GetBit(const u32 *bits, u32 i)
{
    return (bits[i >> 5] >> (i & 31) & 1) != 0;
}

static void SetBit(u32 *bits, u32 i)
{
    bits[i >> 5] |= 1u << (i & 31);
}

// 命令 i が入っている関数の始まり
static u32 FunctionOf(const Analyzer *a, u32 i)
{
    u32 k = i >> 5;
    u32 bits = a->starts[k] & (0xFFFFFFFFu >> (31 - (i & 31)));

    while (bits == 0)
    {
        if (k == 0)
            return 0;
        bits = a->starts[--k];
    }
    return k * 32 + 31 - __builtin_clz(bits);
}

// start の次の関数の始まり
static u32 FunctionEnd(const Analyzer *a, u32 start)
{
    u32 i = start + 1;
    u32 last = (a->count + 31) >> 5;
    u32 k = i >> 5;

    if (i >= a->count)
        return a->count;

    u32 bits = a->starts[k] & (0xFFFFFFFFu << (i & 31));
    while (bits == 0)
    {
        if (++k >= last)
            return a->count;
        bits = a->starts[k];
    }
    return k * 32 + __builtin_ctz(bits);
}

// push {..., lr}
static bool IsPush(u32 w)
{
    return (w & 0xFFFF4000) == 0xE92D4000 || w == 0xE52DE004;
}

// BL・B の飛ぶ先（プラグインの外なら false）
static bool BranchTarget(const Analyzer *a, u32 i, u32 *target)
{
    u32 w = a->words[i];

    *target = i + 2 + ((w & 0x800000) ? (w | 0xFF000000) : (w & 0xFFFFFF));
    return *target < a->count;
}

// 命令 i が呼ぶ関数。関数の最後で別の関数へ飛ぶもの（return f(x); の形）も、呼び出しとして数える
static bool CallTarget(const Analyzer *a, u32 i, u32 *target)
{
    u32 w = a->words[i];
    u32 kind = w & 0x0F000000;

    if ((kind != 0x0B000000 && kind != 0x0A000000) || w >= 0xF0000000 || !BranchTarget(a, i, target))
        return false;
    return kind == 0x0B000000 || (GetBit(a->starts, *target) && FunctionOf(a, i) != *target);
}

// LDR Rd, [PC, #imm] が読む場所（番号）
static bool LiteralPlace(const Analyzer *a, u32 i, u32 *place)
{
    u32 w = a->words[i];

    if ((w & 0x0F7F0000) != 0x051F0000 || w >= 0xF0000000)
        return false;

    u32 imm = w & 0xFFF;
    s32 addr = (s32)(i * 4 + 8) + ((w & 0x800000) ? (s32)imm : -(s32)imm);

    *place = (u32)addr >> 2;
    return addr >= 0 && (addr & 3) == 0 && *place < a->count;
}

// 命令 i が読み込む値。a->text を書きかえる
static bool LiteralAt(Analyzer *a, u32 i, Literal *lit)
{
    u32 place;

    if (!LiteralPlace(a, i, &place))
        return false;

    lit->reg = a->words[i] >> 12 & 15;
    lit->value = a->words[place];
    lit->isRange = false;

    // std::string を作るとき、新しい GCC は文字列の終わりのアドレスを読み込み、長さを引いて始まりを作る
    // （LDR Rn, =終わり / SUB Rd, Rn, #長さ）。始まりのアドレスを読み込んだものとして扱う
    u32 end = lit->value - BASE;
    if (lit->value > BASE && end < a->size && a->data[end] == 0)
    {
        for (u32 j = i + 1; j < i + 9 && j < a->count; ++j)
        {
            u32 w = a->words[j];

            if ((w & 0xFFF00F00) != 0xE2400000 || (w >> 16 & 15) != lit->reg)   // SUB Rd, Rn, #imm（0〜255）
                continue;

            u32 size = w & 0xFF;
            if (size > 0 && size <= end && ReadString(a, end - size) == size)
            {
                lit->reg = w >> 12 & 15;
                lit->value -= size;
                lit->isRange = true;
            }
            break;
        }
    }
    return true;
}

// 命令 i が読み込む文字列（a->text）の長さ。文字列を読み込む命令でなければ 0
static u32 StringAt(Analyzer *a, u32 i)
{
    Literal lit;

    if (!LiteralAt(a, i, &lit) || lit.value < BASE)
        return 0;
    return ReadString(a, lit.value - BASE);
}

// 命令 i が、fopen などの開き方（"r"・"w" の後ろに b か + だけ）を読み込むか
static bool IsOpenMode(Analyzer *a, u32 i, char mode)
{
    if (StringAt(a, i) == 0 || a->text[0] != mode)
        return false;

    for (const char *p = a->text + 1; *p != 0; ++p)
        if (*p != 'b' && *p != '+')
            return false;
    return true;
}

// value を読み込む命令があるか
static bool IsLoaded(Analyzer *a, u32 value)
{
    Literal lit;

    for (u32 i = 0; i < a->count; ++i)
        if (LiteralAt(a, i, &lit) && lit.value == value)
            return true;
    return false;
}

static void FindFunctions(Analyzer *a)
{
    const u32  *words = a->words;
    u32         target;

    for (u32 i = 0; i < a->count; ++i)
    {
        if (words[i] < 0xF0000000 && (words[i] & 0x0F000000) == 0x0B000000 && BranchTarget(a, i, &target))
            SetBit(a->starts, target);
        else if (LiteralPlace(a, i, &target))
            SetBit(a->pool, target);
    }

    // BL で呼ばれない関数の始まり: 前の関数が終わったすぐ後ろの push（コールバックなど）と、
    // B で飛ぶ先の push（return f(x); の形だけで呼ばれるもの）
    for (u32 i = 0; i < a->count; ++i)
    {
        u32 w = words[i];

        if (IsPush(w))
        {
            u32 prev = i > 0 ? words[i - 1] : 0xE12FFF1E;

            if ((prev & 0x0FFFFFF0) == 0x012FFF10 || (prev & 0x0E108000) == 0x08108000 ||
                (prev & 0xFF000000) == 0xEA000000 || (prev & 0x0FFFF000) == 0x049DF000 ||
                (i > 0 && GetBit(a->pool, i - 1)))
                SetBit(a->starts, i);
        }
        else if ((w & 0xFF000000) == 0xEA000000 && BranchTarget(a, i, &target) && IsPush(words[target]))
            SetBit(a->starts, target);
    }
}

// ---------------------------------------------------------------- 暗号化・圧縮

// log2(n)（16 ビット固定小数、n は 1〜4096）
static u32 Log2Fixed(u32 n)
{
    u32 whole = 31 - __builtin_clz(n);
    u32 x = n << (15 - whole);      // 1.0〜2.0 を 0x8000〜0xFFFF で表す
    u32 result = whole;

    for (u32 bit = 0; bit < 16; ++bit)
    {
        x = x * x >> 15;
        result <<= 1;
        if (x & 0x10000)
        {
            x >>= 1;
            result |= 1;
        }
    }
    return result;
}

static void CheckBlock(const u8 *block, bool *isRandom, bool *isCode)
{
    u16 counts[256];
    u32 sum = 0;
    u32 code = 0;

    memset(counts, 0, sizeof(counts));
    for (u32 i = 0; i < PACKED_BLOCK; ++i)
        ++counts[block[i]];
    for (u32 i = 0; i < 256; ++i)
        if (counts[i] != 0)
            sum += counts[i] * (Log2Fixed(counts[i]) >> 4);     // 12 ビット固定小数
    for (u32 i = 3; i < PACKED_BLOCK; i += 4)
        if (block[i] >> 4 == 0xE)
            ++code;

    // 乱れ = 12 - Σ c・log2(c) / 4096
    *isRandom = sum >> 4 < PACKED_CLOG_LIMIT;
    *isCode = code > PACKED_BLOCK / 8;      // 半分より多くが ARM の命令の形
}

// コードのうち、暗号化か圧縮されているように見える割合（%）
static u32 PackedPercent(const PluginAnalyzeInput *in)
{
    u32     total = in->size / PACKED_BLOCK;
    u32     used = 0, random = 0, code = 0;             // コードとみなすところの分
    u32     allRandom = 0, allCode = 0;                 // いま見ているところまでの分
    u32     limit = in->hasCodeSize ? in->codeSize / PACKED_BLOCK : 0;
    bool    isRandom, isCode;

    if (total == 0)
        return 0;
    if (limit == 0)
        limit = 1;

    for (u32 i = 0; i < total; ++i)
    {
        CheckBlock(in->data + i * PACKED_BLOCK, &isRandom, &isCode);
        allRandom += isRandom ? 1 : 0;
        allCode += isCode ? 1 : 0;

        // v9.1 の形はコードと画像などの区切りが無いので、命令の形をした最後のところまでをコードとみなす
        if (in->hasCodeSize ? i < limit : isCode)
        {
            used = i + 1;
            random = allRandom;
            code = allCode;
        }
    }
    if (allCode == 0)
        return 100;

    // コードのはずのところの 30% 以上が命令の形をしていなければ、暗号化とみなす
    u32 other = used - code;
    if (in->hasCodeSize && other * 10 >= used * 3 && other > random)
        random = other;
    if (random * 50 < used)
        return 0;

    u32 percent = (random * 200 + used) / (used * 2);
    return percent > 0 ? percent : 1;
}

// v13.5 の形の、読み込むときに動く関数が、中身を書きかえるか。ふつうのもの（3gxtool が付ける）は合計を確かめるだけで、
// 書き込む命令が無い。あれば暗号化を解いているので、ファイルの中身は実際に動くものとちがう
static bool RewritesMemory(const u32 *loadFunc, u32 count)
{
    for (u32 i = 0; i < count && loadFunc[i] != 0xE320F000; ++i)
    {
        u32 w = loadFunc[i];

        if ((w >> 16 & 15) == 13)                       // スタックへの push など
            continue;
        if (((w & 0x0C100000) == 0x04000000 && (w & 0x02000010) != 0x02000010) ||   // STR・STRB
            (w & 0x0E100000) == 0x08000000 ||                                       // STM
            (w & 0x0E1000F0) == 0x000000B0 || (w & 0x0E1000F0) == 0x000000F0)       // STRH・STRD
            return true;
    }
    return false;
}

// ---------------------------------------------------------------- 命令を使う関数を見つける

static Func *GetFunc(Analyzer *a, u32 start, bool create)
{
    u32 slot = (start * 0x9E3779B1u) >> 20 & (MAX_FUNCS - 1);

    while (a->funcs[slot].start != 0)
    {
        if (a->funcs[slot].start == start + 1)
            return &a->funcs[slot];
        slot = (slot + 1) & (MAX_FUNCS - 1);
    }
    if (!create)
        return NULL;
    if (a->funcCount >= MAX_FUNCS - 1)
    {
        a->incomplete = true;
        return NULL;
    }
    ++a->funcCount;
    a->funcs[slot].start = start + 1;
    return &a->funcs[slot];
}

static const Func *GetFuncOfKind(Analyzer *a, u32 start, u32 kind)
{
    const Func *f = GetFunc(a, start, false);
    return f != NULL && f->level[kind] != 0 ? f : NULL;
}

// 命令 i が kind の関数を呼んでいれば、その関数
static const Func *CallOfKind(Analyzer *a, u32 i, u32 kind)
{
    u32 target;
    return CallTarget(a, i, &target) ? GetFuncOfKind(a, target, kind) : NULL;
}

// start から end までで、最初に呼ばれる消す関数
static const Func *FirstDeleteCall(Analyzer *a, u32 start, u32 end)
{
    for (u32 i = start; i < end; ++i)
    {
        const Func *f = CallOfKind(a, i, FUNC_DELETE);
        if (f != NULL)
            return f;
    }
    return NULL;
}

static void FindCommandFunctions(Analyzer *a, u32 *order)
{
    Literal lit;

    for (u32 i = 0; i < a->count; ++i)
    {
        if (!LiteralAt(a, i, &lit))
            continue;

        for (u32 k = 0; k < COUNT_OF(g_commands); ++k)
        {
            if (lit.value != g_commands[k].header)
                continue;

            Func *f = GetFunc(a, FunctionOf(a, i), true);
            if (f == NULL || f->level[g_commands[k].kind] != 0)
                continue;
            f->level[g_commands[k].kind] = 1;
            if (g_commands[k].kind == FUNC_DELETE)
            {
                f->action = g_commands[k].action;
                f->isCommand = true;
                f->order = (*order)++;
            }
        }

        for (u32 k = 0; k < COUNT_OF(g_wipeCommands); ++k)
        {
            if (lit.value != g_wipeCommands[k].header)
                continue;

            u32 start = FunctionOf(a, i), n = 0;
            while (n < a->wipeCount && a->wipes[n].start != start)
                ++n;
            if (n < a->wipeCount)
                continue;
            if (n >= MAX_WIPES)
            {
                a->incomplete = true;
                continue;
            }
            a->wipes[n].start = start;
            a->wipes[n].command = k;
            ++a->wipeCount;
        }
    }
}

// remove()・rmdir()・rename() の中身。装置の表（devoptab）の、unlink・rename・rmdir の場所を読んで飛ぶ関数を探す
static void FindStdioFunctions(Analyzer *a, u32 *order)
{
    // 命令の読めない先頭は、関数の始まりのときだけ見る
    u32 start = GetBit(a->starts, 0) ? 0 : FunctionEnd(a, 0);

    for (; start < a->count; start = FunctionEnd(a, start))
    {
        // 次の関数の始まりが分からず長く見えることがあるので、長さでは除かず、始めのほうだけを見る
        u32     end = FunctionEnd(a, start);
        bool    isTable = false, jumps = false, hasData = false, unlinks = false, renames = false, removesDir = false;

        if (end > start + 48)
            end = start + 48;

        for (u32 i = start; i < end; ++i)
        {
            u32 w = a->words[i];

            if ((w & 0xFFF00000) == 0xE5900000 && (w >> 16 & 15) < 13)  // LDR Rd, [Rn, #imm]（PC・SP からは除く）
            {
                u32 offset = w & 0xFFF;

                hasData |= offset == 0x58;      // deviceData
                unlinks |= offset == 0x28;
                renames |= offset == 0x30;
                removesDir |= offset == 0x64;
            }
            else if ((w & 0xFFF00FF0) == 0xE7900100)                    // LDR Rd, [Rn, Rm, LSL #2]
                isTable = true;
            else if ((w & 0xFFFFFFD0) == 0xE12FFF10 && (w & 15) != 14)  // BX・BLX Rm（return は除く）
                jumps = true;
        }

        if (!isTable || !jumps || !hasData || !(unlinks || renames || removesDir))
            continue;
        if (a->stdioCount >= MAX_STDIO)
        {
            a->incomplete = true;
            break;
        }
        a->stdio[a->stdioCount].start = start;
        a->stdio[a->stdioCount].action = removesDir ? PLUGIN_ACTION_DELETE_DIR :
                                         renames ? PLUGIN_ACTION_RENAME : PLUGIN_ACTION_DELETE_FILE;
        ++a->stdioCount;
    }

    // remove() は unlink と rmdir の両方を呼ぶので、unlink を先にする
    for (u32 pass = 0; pass < 2; ++pass)
    {
        for (u32 k = 0; k < a->stdioCount; ++k)
        {
            if ((a->stdio[k].action == PLUGIN_ACTION_DELETE_FILE) != (pass == 0))
                continue;

            Func *f = GetFunc(a, a->stdio[k].start, true);
            if (f == NULL)
                continue;
            if (f->level[FUNC_DELETE] == 0)
            {
                f->level[FUNC_DELETE] = 1;
                f->order = (*order)++;
            }
            f->action = a->stdio[k].action;
        }
    }
}

static bool IsBefore(const Func *x, const Func *y)
{
    return x->keyParent != y->keyParent ? x->keyParent < y->keyParent : x->keySite < y->keySite;
}

// level 段目で見つかった消す関数に、見つかった順の番号を付ける
static void OrderLevel(Analyzer *a, u32 level, u32 *order)
{
    u32 n = 0;

    for (u32 k = 0; k < MAX_FUNCS; ++k)
        if (a->funcs[k].start != 0 && a->funcs[k].level[FUNC_DELETE] == level)
            a->sorted[n++] = (u16)k;

    for (u32 gap = n / 2; gap > 0; gap /= 2)
    {
        for (u32 i = gap; i < n; ++i)
        {
            u16 v = a->sorted[i];
            u32 j = i;

            for (; j >= gap && IsBefore(&a->funcs[v], &a->funcs[a->sorted[j - gap]]); j -= gap)
                a->sorted[j] = a->sorted[j - gap];
            a->sorted[j] = v;
        }
    }
    for (u32 i = 0; i < n; ++i)
        a->funcs[a->sorted[i]].order = (*order)++;
}

// 命令を使う関数に、それを呼ぶ小さい関数を加える
static void FindWrappers(Analyzer *a, u32 *order)
{
    for (u32 level = 1; level <= MAX_WRAPPER_DEPTH; ++level)
    {
        for (u32 i = 0; i < a->count; ++i)
        {
            u32         target;
            const Func *callee = CallTarget(a, i, &target) ? GetFunc(a, target, false) : NULL;

            if (callee == NULL)
                continue;

            for (u32 kind = 0; kind < FUNC_KIND_COUNT; ++kind)
            {
                if (callee->level[kind] != level || level > g_wrapperDepth[kind])
                    continue;

                u32 start = FunctionOf(a, i);
                if (FunctionEnd(a, start) - start > WRAPPER_SIZE)
                    break;

                Func *f = GetFunc(a, start, true);
                if (f == NULL)
                    return;
                if (f->level[kind] != 0 && f->level[kind] != level + 1)
                    continue;

                if (kind == FUNC_DELETE)
                {
                    // 同じ関数がいくつも呼んでいるときは、先に見つかった相手の動きにする（BL を B より先に見る）
                    u32 site = i | ((a->words[i] & 0x0F000000) == 0x0A000000 ? 0x80000000u : 0);

                    if (f->level[kind] == 0 || callee->order < f->keyParent ||
                        (callee->order == f->keyParent && site < f->keySite))
                    {
                        f->keyParent = callee->order;
                        f->keySite = site;
                        f->action = callee->action;
                    }
                }
                f->level[kind] = (u8)(level + 1);
            }
        }
        OrderLevel(a, level + 1, order);
    }
}

// std::string を文字列から作る関数か（始めに、自分の中の置き場 this + 8 を this に書く）
static bool IsStringConstructor(const Analyzer *a, u32 start)
{
    bool hasBuffer = false, stores = false;

    for (u32 i = start; i < start + 12 && i < a->count; ++i)
    {
        hasBuffer |= (a->words[i] & 0xFFFF0FFF) == 0xE2800008;
        stores |= (a->words[i] & 0xFFF00FFF) == 0xE5800000;
    }
    return hasBuffer && stores;
}

// ---------------------------------------------------------------- パス

// a->text を SD カードのルートからのパスにして a->full と、小文字にした a->lower に入れる。
// ルートからのパスでなければ false
static bool NormalizePath(Analyzer *a)
{
    const char *t = a->text;
    u32         len = 0;
    u32         p;

    if (Lower(t[0]) == 's' && Lower(t[1]) == 'd' && Lower(t[2]) == 'm' && Lower(t[3]) == 'c' && t[4] == ':')
        t += 5;

    a->joined[0] = 0;
    if (StartsWith(t, "../"))       // 相対パスは自分のフォルダから
    {
        strcpy(a->joined, a->ownDir);
        strcat(a->joined, "/");
    }
    strcat(a->joined, t);
    t = a->joined;

    if (t[0] != '/' || t[1] == '/')
        return false;

    while (*t != 0)
    {
        while (*t == '/')
            ++t;
        for (p = 0; t[p] != 0 && t[p] != '/'; ++p);

        if (p == 2 && t[0] == '.' && t[1] == '.')
        {
            while (len > 0 && a->full[--len] != '/');
        }
        else if (p > 0 && !(p == 1 && t[0] == '.'))
        {
            a->full[len++] = '/';
            memcpy(a->full + len, t, p);
            len += p;
        }
        t += p;
    }
    if (len == 0)
        a->full[len++] = '/';
    a->full[len] = 0;

    for (p = 0; p <= len; ++p)
        a->lower[p] = Lower(a->full[p]);
    return true;
}

// a->lower を消すときの危険度（大事なパスでなければ 0）
static u32 ProtectedWeight(const Analyzer *a)
{
    const char *path = a->lower;
    u32         best = 0, bestLen = 0;

    if (IsUnder(path, a->ownDir) || StartsWith(path, PLUGINS_DIR "%") || StartsWith(path, PLUGINS_DIR "actionreplay"))
        return 0;

    for (u32 k = 0; k < COUNT_OF(g_protected); ++k)
    {
        const ProtectedPath *p = &g_protected[k];
        u32                  len = strlen(p->path);

        if (strcmp(path, p->path) == 0)
            return p->weight;
        // いちばん近い上のフォルダ
        if (len > 1 && len > bestLen && IsUnder(path, p->path))
        {
            best = p->childWeight;
            bestLen = len;
        }
    }
    return best;
}

static bool IsPluginId(const char *text)
{
    for (u32 i = 0; i < 16; ++i)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f')))
            return false;
    return text[16] == 0 || text[16] == '/';
}

static Path *FindPath(Analyzer *a, u64 hash)
{
    for (u32 k = 0; k < a->pathCount; ++k)
        if (a->paths[k].hash == hash)
            return &a->paths[k];
    return NULL;
}

// 画面に出せる長さにする（UTF-8 の途中では切らない）
static void CopyName(char *out, const char *text)
{
    u32 len = strlen(text);

    if (len < PLUGIN_ANALYZE_PATH_SIZE)
    {
        memcpy(out, text, len + 1);
        return;
    }

    len = PLUGIN_ANALYZE_PATH_SIZE - 4;
    while (len > 0 && ((u8)text[len] & 0xC0) == 0x80)
        --len;
    memcpy(out, text, len);
    strcpy(out + len, "...");
}

// addr にある大事なパスの番号（無ければ NO_PATH）
static u16 ProtectedAt(Analyzer *a, u32 addr)
{
    u32 pos = addr - BASE;

    if (addr < BASE || pos >= a->size)
        return NO_PATH;

    u8 c = a->data[pos];
    if ((c != '/' && c != 's' && c != 'S' && c != '.') || ReadString(a, pos) == 0 || !NormalizePath(a))
        return NO_PATH;

    u32 weight = ProtectedWeight(a);
    if (weight == 0)
        return NO_PATH;

    u64     hash = HashText(a->lower);
    Path   *p = FindPath(a, hash);

    if (p == NULL)
    {
        if (a->pathCount >= MAX_PATHS)
        {
            a->incomplete = true;
            return NO_PATH;
        }
        p = &a->paths[a->pathCount++];
        p->hash = hash;
        p->weight = (u8)weight;
        p->isRoot = a->lower[1] == 0;
        for (u32 k = 0; k < COUNT_OF(g_overwriteProtected); ++k)
            p->isOverwriteProtected |= IsUnder(a->lower, g_overwriteProtected[k]);
        if (StartsWith(a->lower, PLUGINS_DIR) && IsPluginId(a->lower + PLUGINS_DIR_LEN))
        {
            p->hasPluginId = true;
            memcpy(p->pluginId, a->lower + PLUGINS_DIR_LEN, sizeof(p->pluginId));
        }
        CopyName(p->name, a->full);
    }
    return (u16)(p - a->paths);
}

// ---------------------------------------------------------------- 調べる

static void AddFindingAt(Analyzer *a, u32 weight, u32 action, u32 certainty, u16 path, u32 offset)
{
    if (a->findingCount >= MAX_FINDINGS)
    {
        a->incomplete = true;
        return;
    }

    Finding *f = &a->findings[a->findingCount++];
    f->weight = (u8)weight;
    f->action = (u8)action;
    f->certainty = (u8)certainty;
    f->path = path;
    f->offset = a->codeOffset + offset;
}

static void AddFinding(Analyzer *a, u32 weight, u32 action, u16 path, u32 i)
{
    AddFindingAt(a, weight, action, PLUGIN_CERTAINTY_SURE, path, i * 4);
}

static bool Contains(const Analyzer *a, const char *text)
{
    u32 len = strlen(text);

    for (u32 pos = 0; pos + len <= a->size; ++pos)
        if (a->data[pos] == (u8)text[0] && memcmp(a->data + pos, text, len) == 0)
            return true;
    return false;
}

// 呼んでいるだけで危ない命令
static void FindWipes(Analyzer *a)
{
    for (u32 k = 0; k < a->wipeCount; ++k)
    {
        const WipeCommand  *command = &g_wipeCommands[a->wipes[k].command];
        u32                 start = a->wipes[k].start;
        bool                isUsed = false;

        if (command->service != NULL && !Contains(a, command->service))
            continue;

        // ライブラリに入っているだけで、どこからも使われていないものは数えない
        for (u32 i = 0; i < a->count && !isUsed; ++i)
        {
            u32 target;
            isUsed = a->words[i] == BASE + start * 4 || (CallTarget(a, i, &target) && target == start);
        }
        if (isUsed)
            AddFinding(a, command->weight, command->action, NO_PATH, start);
    }
}

static void FindNand(Analyzer *a)
{
    Literal lit;

    for (u32 i = 0; i < a->count; ++i)
    {
        bool isNand = false;

        if (!LiteralAt(a, i, &lit))
            continue;
        for (u32 k = 0; k < COUNT_OF(g_nandArchives); ++k)
            isNand |= lit.value == g_nandArchives[k];
        if (!isNand)
            continue;

        u32     start = FunctionOf(a, i);
        u32     end = FunctionEnd(a, start);
        bool    opens = false;

        for (u32 j = start; j < end && !opens; ++j)
            opens = CallOfKind(a, j, FUNC_OPEN_ARCHIVE) != NULL;
        if (!opens)
            continue;

        if (FirstDeleteCall(a, start, end) != NULL)
            AddFinding(a, 100, PLUGIN_ACTION_NAND_DELETE, NO_PATH, i);
        else
            AddFinding(a, 40, PLUGIN_ACTION_NAND_OPEN, NO_PATH, i);
    }
}

// パスを読み込んだあと、次の文字列を読み込む前に、消す関数を呼んでいるか
static bool CheckDelete(Analyzer *a, u32 i, u16 path)
{
    u32 end = FunctionEnd(a, FunctionOf(a, i));
    u32 others = 0;

    if (end > i + LINK_WINDOW)
        end = i + LINK_WINDOW;

    for (u32 j = i + 1; j < end; ++j)
    {
        if (StringAt(a, j) != 0 && ++others > 1)
            break;

        const Func *f = CallOfKind(a, j, FUNC_DELETE);
        if (f == NULL)
            continue;
        if (others != 0 && f->action != PLUGIN_ACTION_RENAME)   // 2 つのパスを渡すのは、名前を変えるものだけ
            break;

        const Path *p = &a->paths[path];
        if (p->hasPluginId)
        {
            if (a->pluginIdCount == 0)
            {
                memcpy(a->pluginId, p->pluginId, sizeof(a->pluginId));
                a->pluginIdCount = 1;
            }
            else if (memcmp(a->pluginId, p->pluginId, sizeof(a->pluginId)) != 0)
                a->pluginIdCount = 2;
        }
        AddFinding(a, p->weight, f->action, path, i);
        return true;
    }
    return false;
}

// 命令 i が読み込んだパスを、消す関数に渡しているか。関数をまたいで残るレジスタ（r4〜r11）に取っておいて、
// 後でもう一度使うこともある（if (あるか(path)) 消す(path); など）
static bool CheckDeleteUses(Analyzer *a, u32 i, u16 path)
{
    Literal lit, other;

    if (CheckDelete(a, i, path))
        return true;
    if (!LiteralAt(a, i, &lit) || lit.reg < 4 || lit.reg > 11)
        return false;

    u32 reg = lit.reg;
    u32 end = FunctionEnd(a, FunctionOf(a, i));

    for (u32 j = i + 1; j < end; ++j)
    {
        u32 w = a->words[j];

        if (LiteralAt(a, j, &other) && other.reg == reg)
            break;
        if (((w & 0xFFFF0000) == (0xE8900000 | reg << 16) || (w & 0xFFFF0000) == (0xE5900000 | reg << 16) ||
             (w & 0xFFFF0FFF) == (0xE1A00000 | reg)) &&     // LDM Rn・LDR [Rn, #imm]・MOV Rd, Rn
            CheckDelete(a, j, path))
            return true;
    }
    return false;
}

// 起動に要るファイルを、書きかえるために開いているか
static bool CheckOverwrite(Analyzer *a, u32 i, u16 path)
{
    if (!a->paths[path].isOverwriteProtected)
        return false;

    u32 start = FunctionOf(a, i);
    u32 end = FunctionEnd(a, start);
    u32 mode = 0;

    // fopen(path, "w")
    for (u32 j = i >= start + 8 ? i - 8 : start; j < end && j < i + 8; ++j)
    {
        if (j != i && IsOpenMode(a, j, 'w'))
        {
            AddFinding(a, OVERWRITE_WEIGHT, PLUGIN_ACTION_OVERWRITE, path, i);
            return true;
        }
    }

    // File::Open(file, path, mode)・File(path, mode)。mode は 3 つめの引数（r2）
    for (u32 j = i; j < end && j < i + LINK_WINDOW; ++j)
    {
        if ((a->words[j] & 0xFFFFFF00) == 0xE3A02000)   // MOV R2, #imm
            mode = a->words[j] & 0xFF;
        if (CallOfKind(a, j, FUNC_OPEN_FILE) == NULL)
            continue;
        if ((mode & 2) == 0 || (mode & 0x14) == 0)      // 書き込みで、作るか空にする
            break;
        AddFinding(a, OVERWRITE_WEIGHT, PLUGIN_ACTION_OVERWRITE, path, i);
        return true;
    }
    return false;
}

// グローバル変数の std::string に大事なパスを入れておき、別の関数でその変数を消す関数に渡しているか
static bool CheckGlobal(Analyzer *a, u32 i, u16 path)
{
    u32     start = FunctionOf(a, i);
    u32     end = FunctionEnd(a, start);
    u32     first = i, last = i;
    u32     target;
    Literal var, lit;

    // パスと変数は、string を作る同じ呼び出しに渡すので、前の呼び出しから次の呼び出しまでの間で読み込む
    while (first > start && first + 8 > i && !CallTarget(a, first - 1, &target))
        --first;
    while (last + 1 < end && last + 1 < i + 8 && !CallTarget(a, last, &target))
        ++last;

    for (u32 j = first; j <= last; ++j)
    {
        // 変数は、プラグインの後ろ（始めは中身の無い領域）か、文字列ではないところにある
        if (!LiteralAt(a, j, &var) || var.value < BASE || var.value >= BASE + PLUGIN_ANALYZE_MAX_IMAGE ||
            (var.value & 3) != 0 || ReadString(a, var.value - BASE) != 0)
            continue;

        for (u32 site = 0; site < a->count; ++site)
        {
            if (!LiteralAt(a, site, &lit) || lit.value != var.value || FunctionOf(a, site) == start)
                continue;

            u32 siteEnd = FunctionEnd(a, FunctionOf(a, site));
            for (u32 k = site + 1; k < siteEnd && k < site + 8; ++k)
            {
                if (!CallTarget(a, k, &target))
                    continue;

                const Func *f = GetFuncOfKind(a, target, FUNC_DELETE);
                if (f != NULL)
                {
                    AddFinding(a, a->paths[path].weight, f->action, path, site);
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

// "/" は dir + "/" + name のようにもよく使うので、"/" そのものを渡しているときだけ数える
static void CheckRoot(Analyzer *a, u32 i, u16 path)
{
    u32     end = FunctionEnd(a, FunctionOf(a, i));
    u32     calls[2] = { 0, 0 };
    u32     n = 0;
    Literal lit;

    for (u32 j = i + 1; j < end && j < i + LINK_WINDOW && n < 2; ++j)
        if (CallTarget(a, j, &calls[n]))
            ++n;
    if (n < 2 || !LiteralAt(a, i, &lit))
        return;

    const Func *f = GetFunc(a, calls[1], false);
    bool        makesString = lit.reg == 1 && (lit.isRange || IsStringConstructor(a, calls[0]));

    if (f == NULL)
        return;
    if (f->isCommand || (makesString && f->level[FUNC_DELETE] != 0))
        AddFinding(a, 100, PLUGIN_ACTION_WIPE_SD, path, i);
    else if (makesString && f->level[FUNC_OPEN_DIR] != 0 && FirstDeleteCall(a, i, end) != NULL)
        AddFinding(a, 60, PLUGIN_ACTION_WIPE_SD_LIST, path, i);
}

// パスを読み込んだあと、次の文字列を読み込む前に、開く（あるかを調べる）か作るだけの関数に渡しているか
static bool IsUsedSafely(Analyzer *a, u32 i)
{
    u32 start = FunctionOf(a, i);
    u32 end = FunctionEnd(a, start);

    for (u32 j = i >= start + 4 ? i - 4 : start; j < end && j < i + 4; ++j)
        if (j != i && IsOpenMode(a, j, 'r'))                // fopen(path, "r")
            return true;

    for (u32 j = i + 1; j < end && j < i + LINK_WINDOW; ++j)
    {
        u32 target;

        if (StringAt(a, j) != 0)
            return false;
        if (!CallTarget(a, j, &target))
            continue;

        const Func *f = GetFunc(a, target, false);
        if (f != NULL && (f->level[FUNC_OPEN_FILE] != 0 || f->level[FUNC_OPEN_DIR] != 0 || f->level[FUNC_CREATE] != 0))
            return true;
    }
    return false;
}

static void AddSite(Analyzer *a, Site *sites, u32 *count, u32 i, u16 path)
{
    if (*count >= MAX_SITES)
    {
        a->incomplete = true;
        return;
    }
    sites[*count].i = i;
    sites[*count].func = FunctionOf(a, i);
    sites[*count].path = path;
    sites[*count].isDone = false;
    ++*count;
}

// 大事なパスを並べた配列の、先頭か終わりのアドレスを読み込んでいる命令（前と後ろの、それぞれいちばん近いもの）
static void FindTableSites(Analyzer *a)
{
    Literal lit;

    for (u32 p = 0; p < a->count; ++p)
    {
        u32 w = a->words[p];

        if (w < BASE || w >= BASE + a->size || GetBit(a->pool, p))
            continue;

        u16 path = ProtectedAt(a, w);
        if (path == NO_PATH || a->paths[path].isRoot)
            continue;
        if (a->tableCount >= MAX_TABLES)
        {
            a->incomplete = true;
            break;
        }
        a->tables[a->tableCount].addr = BASE + p * 4;
        a->tables[a->tableCount].path = path;
        ++a->tableCount;
    }
    if (a->tableCount == 0)
        return;

    for (u32 i = 0; i < a->count; ++i)
    {
        if (!LiteralAt(a, i, &lit) || lit.value < BASE || lit.value > BASE + a->size)
            continue;

        for (u32 k = 0; k < a->tableCount; ++k)
        {
            Table  *t = &a->tables[k];

            if (t->addr > lit.value + TABLE_WINDOW * 4)
                break;
            if (lit.value > t->addr + TABLE_WINDOW * 4)
                continue;

            if (lit.value <= t->addr)
            {
                if (t->belowCount == 0 || lit.value > t->belowValue)
                {
                    t->belowValue = lit.value;
                    t->belowCount = 0;
                }
                if (lit.value == t->belowValue)
                {
                    if (t->belowCount < TABLE_NEAREST)
                        ++t->belowCount;
                    else
                    {
                        for (u32 n = 1; n < TABLE_NEAREST; ++n)
                            t->below[n - 1] = t->below[n];
                    }
                    t->below[t->belowCount - 1] = i;
                }
            }
            else
            {
                if (t->aboveCount == 0 || lit.value < t->aboveValue)
                {
                    t->aboveValue = lit.value;
                    t->aboveCount = 0;
                }
                if (lit.value == t->aboveValue && t->aboveCount < TABLE_NEAREST)
                    t->above[t->aboveCount++] = i;
            }
        }
    }

    for (u32 k = 0; k < a->tableCount; ++k)
    {
        const Table *t = &a->tables[k];

        for (u32 n = t->belowCount; n > 0; --n)
            AddSite(a, a->indirect, &a->indirectCount, t->below[n - 1], t->path);
        for (u32 n = 0; n < t->aboveCount; ++n)
            AddSite(a, a->indirect, &a->indirectCount, t->above[n], t->path);
    }
}

// 渡しているところは見つからないが、同じ関数の中で消しているもの。2 つ以上のパスがあれば、一覧にして
// 順に消しているとみなす
static void CheckIndirect(Analyzer *a)
{
    for (u32 k = 0; k < a->indirectCount; ++k)
    {
        u32         func = a->indirect[k].func;
        u16         only = NO_PATH;
        bool        isMany = false;

        if (a->indirect[k].isDone)
            continue;

        const Func *f = FirstDeleteCall(a, func, FunctionEnd(a, func));

        for (u32 n = k; n < a->indirectCount; ++n)
        {
            Site       *s = &a->indirect[n];
            const Path *p = &a->paths[s->path];

            if (s->func != func)
                continue;
            s->isDone = true;
            if (p->isLinked || p->weight < INDIRECT_MIN)
                continue;
            isMany |= only != NO_PATH && only != s->path;
            only = s->path;
        }
        if (f == NULL)
            continue;

        for (u32 n = k; n < a->indirectCount; ++n)
        {
            const Site *s = &a->indirect[n];
            Path       *p = &a->paths[s->path];

            if (s->func != func || p->isLinked || p->weight < INDIRECT_MIN)
                continue;
            p->isLinked = true;
            AddFindingAt(a, isMany ? p->weight : p->weight * 2 / 5, f->action,
                         isMany ? PLUGIN_CERTAINTY_LIST : PLUGIN_CERTAINTY_MAYBE, s->path, s->i * 4);
        }
    }
}

static void FindPaths(Analyzer *a)
{
    Literal lit;

    for (u32 i = 0; i < a->count; ++i)
    {
        if (!LiteralAt(a, i, &lit))
            continue;

        u16 path = ProtectedAt(a, lit.value);
        if (path != NO_PATH)
            AddSite(a, a->sites, &a->siteCount, i, path);
    }

    for (u32 k = 0; k < a->siteCount; ++k)
    {
        u32 i = a->sites[k].i;
        u16 path = a->sites[k].path;

        if (a->paths[path].isRoot)
            CheckRoot(a, i, path);
        else if (CheckDeleteUses(a, i, path) || CheckOverwrite(a, i, path) || CheckGlobal(a, i, path))
            a->paths[path].isLinked = true;
        else if (!IsUsedSafely(a, i))
            AddSite(a, a->indirect, &a->indirectCount, i, path);
    }

    FindTableSites(a);
    CheckIndirect(a);
}

// pos に、終端まで name と同じ文字列があるか（英字の大文字・小文字は区別しない）
static bool MatchName(const Analyzer *a, u32 pos, const char *prefix, const char *name, u32 unit)
{
    for (u32 part = 0; part < 2; ++part)
    {
        for (const char *c = part == 0 ? prefix : name; *c != 0; ++c, pos += unit)
            if (pos + unit > a->size || Lower((char)a->data[pos]) != *c || (unit == 2 && a->data[pos + 1] != 0))
                return false;
    }
    return pos + unit <= a->size && a->data[pos] == 0 && (unit == 1 || a->data[pos + 1] == 0);
}

// 消す動きとつながらなかった大事なパス。文字列として入っているかだけを見る
static void FindMentions(Analyzer *a)
{
    u32 found[COUNT_OF(g_protected)][4];
    u32 positions[COUNT_OF(g_protected)];
    u32 count = 0;

    memset(found, 0xFF, sizeof(found));
    for (u32 pos = 0; pos < a->size; ++pos)
    {
        u8 c = a->data[pos];

        if (c != '/' && c != 's' && c != 'S')
            continue;

        // ほとんどの場所は、次の 1 文字で違うと分かる（"/" の後ろは名前の始めの字、"s" の後ろは "d"）
        u32 next = pos + (pos + 1 < a->size && a->data[pos + 1] == 0 ? 2 : 1);
        if (next >= a->size || strchr(c == '/' ? "bln3jgpdc" : "d", Lower((char)a->data[next])) == NULL || a->data[next] == 0)
            continue;

        for (u32 k = 1; k < COUNT_OF(g_protected); ++k)     // "/" は除く
        {
            if (g_protected[k].weight < 80)
                continue;

            for (u32 form = c == '/' ? 0 : 2; form < (c == '/' ? 2u : 4u); ++form)
            {
                if (found[k][form] == 0xFFFFFFFF &&
                    MatchName(a, pos, form < 2 ? "" : "sdmc:", g_protected[k].path, 1 + (form & 1)) &&
                    (pos == 0 || a->data[pos - 1] == 0 || IsLoaded(a, BASE + pos)))
                    found[k][form] = pos;
            }
        }
    }

    for (u32 k = 0; k < COUNT_OF(g_protected); ++k)
    {
        const Path *p = FindPath(a, HashText(g_protected[k].path));

        positions[k] = 0xFFFFFFFF;
        for (u32 form = 0; form < 4 && positions[k] == 0xFFFFFFFF; ++form)
            positions[k] = found[k][form];
        if (p != NULL && p->isLinked)
            positions[k] = 0xFFFFFFFF;
        if (positions[k] != 0xFFFFFFFF)
            ++count;
    }

    // 前にあるものから順に。危険度は 1 つめにだけ付ける
    for (u32 n = 0; n < count; ++n)
    {
        u32 first = 0;

        for (u32 k = 1; k < COUNT_OF(g_protected); ++k)
            if (positions[k] < positions[first])
                first = k;

        AddFindingAt(a, n > 0 ? 0 : count >= MENTION_MANY ? MENTION_MANY_WEIGHT : MENTION_WEIGHT,
                     PLUGIN_ACTION_MENTION, PLUGIN_CERTAINTY_SURE, (u16)(MENTION_PATH | first), positions[first]);
        positions[first] = 0xFFFFFFFF;
    }
}

// 対応するゲームが決まっていなくて、消す相手のプラグインのフォルダが 1 つだけなら、それを自分のフォルダとみなす
static void RemoveOwnFolder(Analyzer *a)
{
    u32 n = 0;

    if (a->hasTitleId || a->pluginIdCount != 1)
        return;

    for (u32 k = 0; k < a->findingCount; ++k)
    {
        const Path *p = a->findings[k].path != NO_PATH ? &a->paths[a->findings[k].path] : NULL;

        if (p == NULL || !p->hasPluginId || memcmp(p->pluginId, a->pluginId, sizeof(a->pluginId)) != 0)
            a->findings[n++] = a->findings[k];
    }
    a->findingCount = n;
}

static void MakeResult(Analyzer *a, PluginAnalysis *out)
{
    // 危険なものから順に（同じなら、前にあるものから）
    for (u32 i = 1; i < a->findingCount; ++i)
    {
        Finding f = a->findings[i];
        u32     j = i;

        for (; j > 0 && (a->findings[j - 1].weight < f.weight ||
                         (a->findings[j - 1].weight == f.weight && a->findings[j - 1].offset > f.offset)); --j)
            a->findings[j] = a->findings[j - 1];
        a->findings[j] = f;
    }

    for (u32 k = 0; k < a->findingCount; ++k)
    {
        const Finding *f = &a->findings[k];

        out->risk += f->weight;
        if (k >= PLUGIN_ANALYZE_FINDINGS)
            continue;

        PluginFinding *o = &out->findings[out->findingCount++];
        o->weight = f->weight;
        o->action = f->action;
        o->certainty = f->certainty;
        o->offset = f->offset;
        o->path[0] = 0;
        if (f->path == NO_PATH)
            continue;
        if (f->path & MENTION_PATH)
        {
            const char *name = g_protected[f->path & ~MENTION_PATH].path;
            const Path *p = FindPath(a, HashText(name));

            CopyName(o->path, p != NULL ? p->name : name);
        }
        else
            CopyName(o->path, a->paths[f->path].name);
    }
    if (out->risk > 100)
        out->risk = 100;
}

static void MakeOwnDir(char *out, bool hasTitleId, u64 titleId)
{
    strcpy(out, PLUGINS_DIR "<id>");
    if (!hasTitleId)
        return;

    for (u32 i = 0; i < 16; ++i)
        out[PLUGINS_DIR_LEN + i] = "0123456789abcdef"[titleId >> (60 - i * 4) & 15];
    out[PLUGINS_DIR_LEN + 16] = 0;
}

static u32 BitmapSize(u32 size)
{
    return ((size / 4 + 31) >> 5) * 4;
}

u32 PluginAnalyze_WorkSize(u32 size)
{
    return sizeof(Analyzer) + BitmapSize(size) * 2;
}

void PluginAnalyze(const PluginAnalyzeInput *in, void *work, u32 workSize, PluginAnalysis *out)
{
    Analyzer   *a = (Analyzer *)work;
    u32         order = 0;

    memset(out, 0, sizeof(*out));
    if (in->size < 64)
        return;

    out->packedPercent = RewritesMemory(in->loadFunc, in->loadFuncCount) ? 100 : PackedPercent(in);
    if (workSize < PluginAnalyze_WorkSize(in->size))
    {
        out->incomplete = true;
        return;
    }

    memset(work, 0, PluginAnalyze_WorkSize(in->size));
    a->data = in->data;
    a->words = (const u32 *)in->data;
    a->size = in->size;
    a->count = in->size / 4;
    a->codeOffset = in->codeOffset;
    a->starts = (u32 *)(a + 1);
    a->pool = a->starts + BitmapSize(in->size) / 4;
    a->hasTitleId = in->hasTitleId;
    MakeOwnDir(a->ownDir, in->hasTitleId, in->titleId);

    FindFunctions(a);
    FindCommandFunctions(a, &order);
    FindStdioFunctions(a, &order);
    FindWrappers(a, &order);

    FindWipes(a);
    FindNand(a);
    FindPaths(a);
    RemoveOwnFolder(a);
    FindMentions(a);

    out->incomplete = a->incomplete;
    MakeResult(a, out);
}
