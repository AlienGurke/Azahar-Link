/*
    3DS Link protocol (started as "melonDS Link")
    Shared between the 3DS-Link homebrew (3DS) and the emulators on the PC
    (melonDS-Link, Azahar-Link). The 3DS app lives in
    github.com/AlienGurke/3DS-Link (include/LinkProto.h); every copy must be
    identical (the emulator builds check this).

    Plain C so both sides can include it. Everything is little-endian,
    which both x86/ARM64 PCs and the 3DS are.

    Transport:
      - TCP (LINK_TCP_PORT on the 3DS): request/response control channel.
        Every message starts with LinkHeader followed by `len` payload bytes.
        Responses echo `cmd | LINK_RESP` and `seq`, and carry a LinkStatus.
      - UDP (LINK_UDP_PORT on the 3DS): input stream 3DS -> PC.
        The PC sends one LINK_UDP_HELLO datagram from the socket it wants
        to receive on (+ u32 LINK_CLIENT_*: which emulator it is); the 3DS then
        streams LinkInputPacket to that address. Both emulators may be connected
        at once: the one whose game is played gets the input, the other one only
        packets with LINK_INPUT_IDLE (no buttons) - it sends no picture then.
      - UDP (LINK_VIDEO_PORT on the 3DS): bottom screen PC -> 3DS as
        changed 8x8 tiles (RGB565). Lost tiles heal through a rolling refresh.
*/

#ifndef MELONDS_LINKPROTO_H
#define MELONDS_LINKPROTO_H

#include <stdint.h>

#define LINK_MAGIC          0x4B4C444Du /* "MDLK" */
#define LINK_VERSION        16u
#define LINK_TCP_PORT       6543
#define LINK_TCP_PORTS      3      /* the 3DS takes the first free of 6543..6545 (a port can stay
                                      taken ~60 s after the app ended); the PC tries them in turn */
#define LINK_UDP_PORT       6544
#define LINK_VIDEO_PORT     6545   /* UDP, PC -> 3DS: bottom screen tiles */

#define LINK_RESP           0x8000u
#define LINK_MAX_PAYLOAD    (256u * 1024u)
#define LINK_MAX_PATH       256u

/* TCP commands */
enum LinkCommand
{
    LINK_CMD_HELLO      = 1, /* in: u32 version [+ u32 LINK_CLIENT_* [+ u32 id of this
                                emulator window (random, not 0) + u32 LINK_HELLOREQ_*]]
                                out: LinkHelloResp */
    LINK_CMD_PING       = 2, /* in: -                      out: -                  */
    LINK_CMD_STAT       = 3, /* in: path                   out: LinkStatResp       */
    LINK_CMD_READ       = 4, /* in: LinkReadReq + path     out: data               */
    LINK_CMD_WRITE      = 5, /* in: LinkWriteReq + path + data   out: -            */
    LINK_CMD_SETSIZE    = 6, /* in: LinkSetSizeReq + path  out: -                  */
    LINK_CMD_LISTDIR    = 7, /* in: path                   out: LinkDirEntry list  */
    LINK_CMD_STATUSTEXT = 8, /* in: utf-8 text (shown on the 3DS)  out: -          */
    LINK_CMD_POLLEVENT  = 9, /* in: -   out: LinkEvent + paths, or LINK_ERR_NOTFOUND */
    LINK_CMD_REPLACE    = 10,/* in: u16 fromLen + from + to: atomically replace `to`
                                with `from` (to may exist)  out: -                */
    LINK_CMD_READSTREAM = 11,/* in: LinkStreamReq + path   out: u64 length, then
                                exactly that many raw bytes right after the
                                response (outside the normal framing). Used for
                                big files: no per-chunk round trips. */
    LINK_CMD_READSTREAMZ= 12,/* like READSTREAM, but after the u64 length the
                                data comes as LinkStreamBlock + payload pieces
                                (LZ4-compressed, a fill byte, or raw) */
    LINK_CMD_SPEEDTEST  = 13,/* in: LinkTuning (only megabytes needed)  out: u64
                                length, then that many bytes from RAM (no SD card,
                                no compression): measures the pure network speed
                                with the given send settings */
    LINK_CMD_GETSTATS   = 14,/* in: -   out: text with the 3DS transfer statistics */
    LINK_CMD_SETTUNING  = 15,/* in: LinkTuning: use these send settings from now on */
    LINK_CMD_GAMELIST   = 16,/* in: -   out: u16 dirLen + ROM folder of the 3DS app,
                                then LinkDirEntry list of its .nds files */
    LINK_CMD_SETONPC    = 17,/* in: file names (one per line) of the games that are
                                completely on the PC (marked in the 3DS list) */
    LINK_CMD_READSTREAMZS=18,/* like READSTREAMZ, but behind the end of the game data
                                in the DS ROM header, blocks are only spot-checked
                                (start and end) instead of read: padding is sent as
                                fill blocks without reading it from the SD card.
                                One spot check that is not padding switches back to
                                full reading for the rest of the stream. */
    LINK_CMD_SDTEST     = 19,/* in: folder (empty = the saves folder)  out: text with
                                timings of different ways to write to the SD card */
    LINK_CMD_ASK        = 20,/* in: u32 id + UTF-8 text: lines separated by '\n', the
                                last two lines are the labels for A and B. Shown on
                                the 3DS; the answer comes as LINK_EVENT_ANSWER.
                                Only the id (no text) takes the question away. */
    LINK_CMD_SESSION    = 21,/* in: u8 flags (LINK_SESSION_*) + UTF-8 name of the game
                                running in melonDS (empty = none). Sent on connect and
                                whenever it changes. */
    LINK_CMD_BACKUPLIST = 22,/* in: u32 token + UTF-8 text: first line the ROM path it
                                belongs to, then one line per save backup on the PC
                                (newest first). Answer to LINK_EVENT_BACKUPS. */
    LINK_CMD_OPTIONS    = 23,/* in: u32 LINK_OPT_* (settings made in the emulator); newer
                                emulators add LinkOptionsExt  out: - */
    /* 24 was a first version of LINK_CMD_ARCREAD without offsets (files over 256 KB
       failed, like the Mii database); it is no longer answered */
    LINK_CMD_ARCREAD    = 25,/* in: LinkArchiveReq + path inside the archive
                                out: u32 size of the whole file, then up to
                                req.length bytes from req.offset.
                                Reads from a 3DS file system archive (system data,
                                extdata, saves), e.g. the Mii database. */
    LINK_CMD_GETTIME    = 26,/* in: -   out: u64 the 3DS clock as games see it
                                (osGetTime: milliseconds since 1900-01-01); newer apps
                                add u64 user time offset (config block 0x30001), u64 the
                                raw RTC (MCU registers, ms since 1900), u64 the RTC as
                                PTM reads it (ms since 1900), u64 config block 0x30002;
                                LINK_TIME_UNKNOWN where not readable; then (newer apps)
                                s64 the time jump made in the app (seconds the RTC is
                                ahead of the real time, 0 = none) */
    LINK_CMD_ARCLIST    = 27,/* in: LinkArchiveReq (offset/length unused) + folder inside
                                the archive  out: LinkDirEntry list (NOTFOUND: no such
                                folder, DENIED: the archive does not exist / no access) */
    LINK_CMD_ARCINFO    = 28,/* in: LinkArchiveReq (offset/length unused), no path
                                out: LinkFormatInfo of the archive */
    LINK_CMD_TITLES     = 29,/* in: -   out: u32 count + u64 title ids installed on the
                                SD card, then u32 count + u64 ids of the game card */
    LINK_CMD_ARCREADZ   = 30,/* like LINK_CMD_ARCREAD (req.length at most
                                LINK_ARCZ_MAX_CHUNK), but out: LinkArcChunk + the data,
                                LZ4-compressed when that is smaller */
    LINK_CMD_ARCHASH    = 31,/* in: LinkArchiveReq + path  out: u64 size + u64 FNV-1a 64
                                of the whole file (to skip files that did not change) */
    LINK_CMD_SYSROMFS   = 33,/* in: LinkRomfsReq  out: LinkArcChunk + data: the RomFS of a
                                system data archive (shared fonts, Mii graphics...) as
                                the 3DS reads it (level 3, decrypted by the console).
                                Only categories 0004009B and 000400DB (system data):
                                anything else is DENIED */
    /* writing a save back (only the emulator's save sync uses these). Savedata changes
       only count after LINK_CMD_ARCCOMMIT; until then closing the archive (another
       archive asked for, the connection gone) throws them away. Extdata has no commit. */
    LINK_CMD_ARCWRITE   = 34,/* in: LinkArcWriteReq + path + data  out: - */
    LINK_CMD_ARCDELETE  = 35,/* in: LinkArchiveReq (offset: 0 file, 1 folder with all in it)
                                + path  out: - (NOTFOUND if it was not there) */
    LINK_CMD_ARCMKDIR   = 36,/* in: LinkArchiveReq + path  out: - (OK if it exists) */
    LINK_CMD_ARCCOMMIT  = 37,/* in: LinkArchiveReq: makes the savedata changes count and
                                closes the archive; offset 1: throws them away instead.
                                For saves on the SD card the game's secure value is deleted
                                after the commit (else the game calls the save damaged) */
    LINK_CMD_SECUREDEL  = 38,/* in: LinkArchiveReq of a save on the SD card: only deletes
                                the game's secure value (repairs a save written before) */
    LINK_CMD_VIDEOCAPS  = 40,/* in: - (newer PCs: u32, LINK_VIDCAP_NACK if they send packets
                                again)   out: u32 LINK_VIDCAP_*: what the 3DS can show */
    LINK_CMD_VIDEOSTATS = 41,/* in: -   out: u32 H.264 frames shown, dropped (waiting for a
                                key frame), packets rebuilt from parity, decoder errors,
                                packets dropped because the decoder was behind - each
                                since the last LINK_CMD_VIDEOSTATS -, then (newer apps) u32
                                the video socket's receive buffer in bytes, u32 freezes
                                (lost frame until the next key frame), u32 their total ms,
                                u32 the longest in ms - again since the last time */
    LINK_CMD_VIDEOPROBE = 42,/* in: -   out: u32 the PC's time of the H.264 picture on the
                                screen (as in its packets), then that picture as the decoder
                                made it: LINK_H264_WIDTH x LINK_H264_HEIGHT u16 RGB565, rows
                                of the coded picture. The PC compares it with what it sent
                                and corrects its colour conversion (LINK_ERR_BADCMD from older
                                apps; LINK_ERR_NOTFOUND if no H.264 picture is shown) */
    LINK_CMD_LIBRARY    = 39,/* in: UTF-8 text, one game per line: title id (hex) TAB path
                                TAB name - the game list of Azahar for the 3DS tab.
                                Picking one sends LINK_EVENT_LAUNCH with the path as ROM
                                path and the title id as romSize.  out: - */
    LINK_CMD_ACTIVITY   = 43,/* the play time exchange (docs/pc-activity.md). in: u8 LINK_ACT_*.
                                LINK_ACT_HELLO + 16 hex digits PC id + u8 length + UTF-8
                                PC name  out: u32 LINK_ACT_MINE/FOREIGN/ASKING/LATER (ASKING:
                                the 3DS asks the user now - ask again in a few s), u32
                                LINK_ACT_COPYALL / LINK_ACT_BUSY, u8 length + this console's
                                folder ("3ds-<id>"), u16 count + 16 hex digits each: PCs that
                                exchange nothing (their copies are not passed on).
                                The files go with LINK_CMD_LISTDIR / READ / WRITE / REPLACE
                                under /3ds/3DS-Link/activity; uploads as "<file>.part" swapped
                                in with REPLACE. LINK_ACT_DONE: the 3DS removes the *.part
                                leftovers. Older apps: LINK_ERR_BADCMD (no exchange) */
    LINK_CMD_PLAYING    = 44,/* in: u64 title id of the game the emulator runs now (0 = none;
                                DS games: 00048004 + game code), sent when it changes and
                                every few seconds  out: u32 1 = this 3DS notes it in its
                                Activity Log itself (played with the 3DS = the 3DS's play
                                time: the PC does not count it), 0 = the PC counts it.
                                Older apps: LINK_ERR_BADCMD (the PC counts it) */
    LINK_CMD_CFGBLOCK   = 45,/* in: u32 block id + u32 size: a block of the 3DS's system
                                settings (only the ones for user name, birthday, language,
                                country; size at most 0x100)  out: the block's data.
                                Older apps: LINK_ERR_BADCMD */
    LINK_CMD_TITLEVER   = 46,/* in: u64 title id (e.g. a game's update, 0004000E...)  out: u16
                                its installed version on the SD card (title version as in the
                                TMD); LINK_ERR_NOTFOUND: not installed. Older apps:
                                LINK_ERR_BADCMD */
    LINK_CMD_ARCLISTHASH= 32,/* like LINK_CMD_ARCLIST, but every entry is followed by a
                                u64 FNV-1a 64 of the file (0 for folders), and the size
                                is the file's own: one request per folder to see what
                                changed */
};

#define LINK_ARCZ_MAX_CHUNK (192u * 1024u)
#define LINK_ACT_HELLO      1u
#define LINK_ACT_DONE       2u
#define LINK_ACT_ASKING     0u
#define LINK_ACT_MINE       1u
#define LINK_ACT_FOREIGN    2u
#define LINK_ACT_LATER      3u
#define LINK_ACT_COPYALL    1u   /* "Copy all data to my PCs" is on */
#define LINK_ACT_BUSY       2u   /* the 3DS is just updating its own folder: try again soon */
#define LINK_FNV64_INIT     0xCBF29CE484222325ull
#define LINK_FNV64_PRIME    0x00000100000001B3ull
/* LINK_CMD_ARC*: when the archive or path cannot be opened, the answer carries the
   3DS result code (u32) as payload, to tell the user why */

/* 3DS file system archives (FS_ArchiveID) and media types used with LINK_CMD_ARCREAD */
#define LINK_ARCHIVE_USER_SAVEDATA  0x567890B2u   /* another title's save: media, low id, high id */
#define LINK_ARCHIVE_EXTDATA        0x00000006u   /* a title's extdata: media SD, extdata id, 0 */
#define LINK_ARCHIVE_SHARED_EXTDATA 0x00000007u
#define LINK_ARCHIVE_NAND_CTR_FS    0x567890ABu   /* CTR-NAND (system titles); no archive path */
#define LINK_MEDIA_NOPATH           0xFFFFFFFFu   /* mediaType: open the archive with an empty path */
#define LINK_MEDIA_NAND             0u
#define LINK_MEDIA_SD               1u
#define LINK_MEDIA_GAMECARD         2u
/* Paths inside archives are UTF-8 here; the 3DS uses them as UTF-16. */
/* the Mii database (Mii Maker): shared extdata F000000B, file /CFL_DB.dat */
#define LINK_MII_EXTDATA_LOW        0xF000000Bu
#define LINK_MII_EXTDATA_HIGH       0x00048000u

/* which emulator is on the PC side (second u32 of LINK_CMD_HELLO, missing = melonDS).
   It decides the picture size and which menus the 3DS app offers. */
#define LINK_CLIENT_MELONDS 0u
#define LINK_CLIENT_AZAHAR  1u
#define LINK_CLIENT_MGBA    2u   /* GBA games (mGBA-Link); older 3DS apps take it for melonDS:
                                    the PC checks LINK_HELLO_MGBA in the answer */

#define LINK_OPT_KEEP_AWAKE 1u     /* closing the 3DS does not put it to sleep (game keeps running) */

/* LINK_CMD_OPTIONS from newer emulators: after the u32 options. The 3DS shows the time
   jump of the emulator, and can set its own clock to the PC's time ("clock from the PC"). */
typedef struct LinkOptionsExt
{
    int64_t timeJump;     /* seconds the emulator's game clock is ahead of the real time
                             (negative: behind; 0 = none) */
    int64_t pcLocalMs;    /* the PC's local time (time zone, summer time) when it was sent,
                             in ms since 1900-01-01 as if it were UTC (like osGetTime) */
} LinkOptionsExt;

#define LINK_SESSION_LAUNCH_DONE 1u   /* a game picked on the 3DS was handled (started or failed) */

/* LINK_CMD_HELLO, fourth u32. The 3DS keeps one connection per emulator: a new one replaces the
   old one. So an emulator that connects again by itself says POLITE and does not push out
   another one that is connected - two windows would throw each other out without end */
#define LINK_HELLOREQ_POLITE 1u

/* LinkHelloResp.flags */
#define LINK_HELLO_VIDEO_OFF 1u       /* the user turned the bottom screen picture off */
#define LINK_HELLO_MGBA      2u       /* this 3DS app knows LINK_CLIENT_MGBA (GBA games) */
#define LINK_HELLO_GBATIME   4u       /* GBA title IDs (Advance Menu's) never go into its Activity
                                         Log: LINK_CMD_PLAYING answers 0 for them (older apps
                                         would note them - the PC sends them only with this) */

/* send settings of the 3DS (0 = keep the current value) */
typedef struct LinkTuning
{
    uint32_t megabytes;   /* SPEEDTEST only */
    uint32_t sndbuf;      /* SO_SNDBUF of the data connection */
    uint32_t piece;       /* bytes per send() call */
    uint32_t sleepUs;     /* pause when the send buffer is full */
    uint32_t flags;       /* LINK_TUNE_* (absent in older senders = 0) */
} LinkTuning;

#define LINK_TUNE_SET       1u   /* `flags` is meant (so 0 can switch options off) */
#define LINK_TUNE_BLOCKING  2u   /* blocking sends during big transfers (like ftpd) */

#define LINK_TIME_UNKNOWN 0xFFFFFFFFFFFFFFFFull

/* Events the 3DS has for melonDS (fetched with LINK_CMD_POLLEVENT) */
enum LinkEventType
{
    LINK_EVENT_LAUNCH = 1,   /* the user picked a game on the 3DS */
    LINK_EVENT_ANSWER = 2,   /* answer to LINK_CMD_ASK: romSize = id, reserved = 0 (A) / 1 (B) */
    LINK_EVENT_SCREENSHOT = 3, /* the user asked for a screenshot on the 3DS; reserved = LINK_SHOT_* */
    LINK_EVENT_LANGUAGE = 4, /* the 3DS app switched language; the code ("de") as the ROM path */
    LINK_EVENT_STOPGAME = 5, /* the user wants the game in melonDS ended */
    LINK_EVENT_RESUME = 6,   /* the user is back in the game (melonDS may unpause) */
    LINK_EVENT_VIDEO = 7,    /* bottom screen picture: reserved = 1 on, 0 off */
    LINK_EVENT_BACKUPS = 8,  /* list the save backups of a game: ROM path as the ROM path */
    LINK_EVENT_RESTORE = 9,  /* load a backup onto the 3DS: ROM path, reserved = index in
                                the list, romSize = token of the list */
    LINK_EVENT_LIBRARY = 10, /* Azahar: send the game list (LINK_CMD_LIBRARY) again */
};

enum LinkStatus
{
    LINK_OK              = 0,
    LINK_ERR_BADCMD      = 1,
    LINK_ERR_BADARGS     = 2,
    LINK_ERR_NOTFOUND    = 3,
    LINK_ERR_IO          = 4,
    LINK_ERR_DENIED      = 5,
    LINK_ERR_VERSION     = 6,
    LINK_ERR_TIMEJUMP    = 7,   /* LINK_CMD_HELLO: a time jump is active on the 3DS - it
                                   has to be undone there first (the answer is filled in) */
    LINK_ERR_BUSY        = 8,   /* LINK_CMD_HELLO with LINK_HELLOREQ_POLITE: the same emulator
                                   is connected from another window or PC (not connected; ask
                                   again now and then) */
};

#if defined(_MSC_VER)
#pragma pack(push, 1)
#define LINK_PACKED
#else
#define LINK_PACKED __attribute__((packed))
#endif

typedef struct LINK_PACKED LinkHeader
{
    uint32_t magic;
    uint16_t cmd;
    uint16_t status;
    uint32_t seq;
    uint32_t len;
} LinkHeader;

typedef struct LINK_PACKED LinkHelloResp
{
    uint32_t version;
    uint16_t udpPort;
    uint16_t isNew3DS;
    char     name[24];
    char     lang[4];        /* language of the 3DS app ("en", "de") */
    uint32_t flags;          /* LINK_HELLO_* */
} LinkHelloResp;

typedef struct LINK_PACKED LinkArchiveReq
{
    uint32_t archive;      /* FS_ArchiveID */
    uint32_t mediaType;    /* the archive's binary path: media type, low id, high id */
    uint32_t lowId;
    uint32_t highId;
    uint32_t offset;       /* part of the file to read */
    uint32_t length;       /* at most LINK_MAX_PAYLOAD - 4 */
    /* followed by the path inside the archive */
} LinkArchiveReq;

/* size and limits an archive was formatted with (same layout as the emulators keep it) */
typedef struct LINK_PACKED LinkFormatInfo
{
    uint32_t totalSize;
    uint32_t directories;
    uint32_t files;
    uint8_t  duplicateData;
    uint8_t  reserved[3];
} LinkFormatInfo;

typedef struct LINK_PACKED LinkRomfsReq
{
    uint64_t titleId;
    uint32_t mediaType;    /* LINK_MEDIA_NAND for system data */
    uint32_t offset;       /* part of the RomFS to read */
    uint32_t length;       /* at most LINK_ARCZ_MAX_CHUNK */
} LinkRomfsReq;

typedef struct LINK_PACKED LinkArcWriteReq
{
    LinkArchiveReq archive;   /* offset: where in the file, length: bytes of data */
    uint32_t fileSize;        /* the size the whole file must have */
    uint16_t pathLen;         /* path follows, then `length` bytes of data */
    uint16_t flags;           /* LINK_AW_* */
} LinkArcWriteReq;

#define LINK_AW_CREATE 1u     /* make the file anew with fileSize (deleted first if there) */

typedef struct LINK_PACKED LinkArcChunk
{
    uint32_t totalSize;    /* of the whole file */
    uint32_t rawLen;       /* bytes of the file in this answer */
    uint8_t  mode;         /* LINK_BLOCK_RAW or LINK_BLOCK_LZ4 */
    uint8_t  reserved[3];
} LinkArcChunk;

typedef struct LINK_PACKED LinkStatResp
{
    uint64_t size;
    uint32_t isDir;
    uint32_t reserved;
} LinkStatResp;

typedef struct LINK_PACKED LinkReadReq
{
    uint64_t offset;
    uint32_t length;   /* <= LINK_MAX_PAYLOAD */
    /* followed by path (no terminator needed, length = header.len - 12) */
} LinkReadReq;

typedef struct LINK_PACKED LinkStreamReq
{
    uint64_t offset;
    uint64_t length;   /* clamped to the file size by the 3DS */
    /* followed by path */
} LinkStreamReq;

/* one piece of a compressed stream (LINK_CMD_READSTREAMZ) */
typedef struct LINK_PACKED LinkStreamBlock
{
    uint32_t rawLen;    /* bytes this block stands for */
    uint32_t encLen;    /* payload bytes that follow (0 for FILL) */
    uint8_t  mode;      /* LINK_BLOCK_* */
    uint8_t  fill;      /* the byte value for LINK_BLOCK_FILL */
    uint16_t reserved;
} LinkStreamBlock;

#define LINK_BLOCK_RAW   0u
#define LINK_BLOCK_LZ4   1u
#define LINK_BLOCK_FILL  2u   /* rawLen times the same byte (padding) */
#define LINK_STREAM_BLOCK_SIZE (256u * 1024u)

typedef struct LINK_PACKED LinkWriteReq
{
    uint64_t offset;
    uint16_t pathLen;
    uint16_t flags;    /* LINK_WRITE_CREATE */
    /* followed by pathLen bytes path, then data */
} LinkWriteReq;

#define LINK_WRITE_CREATE   1u

typedef struct LINK_PACKED LinkSetSizeReq
{
    uint64_t size;
    /* followed by path */
} LinkSetSizeReq;

typedef struct LINK_PACKED LinkEvent
{
    uint32_t type;
    uint32_t reserved;
    uint64_t romSize;
    uint16_t romPathLen;     /* followed by romPathLen bytes ROM path (SD card) */
    uint16_t savePathLen;    /* then savePathLen bytes save path (may not exist yet) */
} LinkEvent;

typedef struct LINK_PACKED LinkDirEntry
{
    uint64_t size;
    uint8_t  isDir;
    uint8_t  nameLen;
    /* followed by nameLen bytes name */
} LinkDirEntry;

/* UDP */
#define LINK_UDP_HELLO      0x4F4C4548u /* "HELO" */
/* Finding the 3DS without its address (a PC setting, off by default): the PC sends
   LINK_UDP_FIND + a u32 nonce (8 bytes) as a broadcast to LINK_UDP_PORT; the 3DS app answers
   the sender with a LinkFindReply. Older apps ignore it, so no new LINK_VERSION. */
#define LINK_UDP_FIND       0x444E4946u /* "FIND" */
#define LINK_UDP_HERE       0x45524548u /* "HERE" */

typedef struct LINK_PACKED LinkFindReply
{
    uint32_t magic;          /* LINK_UDP_HERE */
    uint32_t nonce;          /* as asked */
    uint32_t version;        /* LINK_VERSION */
    char     name[24];       /* "New 3DS" / "3DS", as in LinkHelloResp */
    char     console[24];    /* "3ds-<console id>" as in the play time archive ("" if not known yet) */
} LinkFindReply;

/* 3DS HID bits we forward. The low 12 bits match the DS key layout 1:1
   (A B Select Start Right Left Up Down R L X Y). */
#define LINK_KEY_ZL         (1u << 14)
#define LINK_KEY_ZR         (1u << 15)
#define LINK_KEY_TOUCH      (1u << 20)
#define LINK_KEY_CSTICK_RIGHT (1u << 24)
#define LINK_KEY_CSTICK_LEFT  (1u << 25)
#define LINK_KEY_CSTICK_UP    (1u << 26)
#define LINK_KEY_CSTICK_DOWN  (1u << 27)
#define LINK_KEY_CPAD_RIGHT (1u << 28)
#define LINK_KEY_CPAD_LEFT  (1u << 29)
#define LINK_KEY_CPAD_UP    (1u << 30)
#define LINK_KEY_CPAD_DOWN  (1u << 31)

/* Original mode: the DS bottom screen (256x192) is shown 1:1, centered,
   on the 3DS bottom screen (320x240). Zoom mode: scaled to fill 320x240
   (same 4:3 ratio, factor 1.25). Raw touch is sent too, for reference. */
#define LINK_DS_OFFSET_X    32
#define LINK_DS_OFFSET_Y    24

typedef struct LINK_PACKED LinkInputPacket
{
    uint32_t magic;
    uint32_t id;       /* increments every packet */
    uint32_t keys;     /* hidKeysHeld() */
    int16_t  cpadX, cpadY;
    uint16_t touchX, touchY;
    int16_t  cstickX, cstickY;
    uint16_t dsTouchX, dsTouchY;   /* touch already mapped to DS space (256x192) */
    uint32_t flags;                /* LINK_INPUT_* */
    /* video receipt: highest video packet seq received, and a bitmask of
       which of the 64 seqs up to it arrived (bit n = videoAckSeq - n) */
    uint32_t videoAckSeq;
    uint32_t status;   /* bits 0-7 battery % (255 = unknown), 8-15 WiFi strength 0-3
                          (255 = unknown), 16+ LINK_STATUS_* */
    uint64_t videoAckMask;
} LinkInputPacket;

#define LINK_STATUS_CHARGING  (1u << 16)
#define LINK_STATUS_LIDCLOSED (1u << 17)
#define LINK_STATUS_SLIDER    (1u << 18)   /* bits 24-31: the 3D slider, 0 (down) - 255 */

/* what a screenshot shows */
enum { LINK_SHOT_BOTH = 0, LINK_SHOT_TOP = 1, LINK_SHOT_BOTTOM = 2, LINK_SHOT_SEPARATE = 3, LINK_SHOT_MODES = 4 };

#define LINK_INPUT_DSTOUCH  1u     /* dsTouchX/Y valid: the DS screen is being touched */
#define LINK_INPUT_ZOOM     2u     /* 3DS shows the DS screen enlarged */
#define LINK_INPUT_VIDEOACK 4u     /* videoAckSeq/Mask valid */
#define LINK_INPUT_IDLE     16u    /* the other emulator is the active one: no buttons, no
                                      picture wanted, no echo - only the console state */
#define LINK_INPUT_TOP      32u    /* the 3DS shows the top screen now (its setting is on and
                                      no menu covers it): send it too (LINK_FRAME_TOP) */
#define LINK_INPUT_NOBOTTOM 64u    /* the bottom picture is off on the 3DS: with LINK_INPUT_TOP
                                      only the top screen (LINK_FRAME_NOBOTTOM), else nothing */
#define LINK_INPUT_NEEDKEY  8u     /* H.264: the 3DS lost a frame it could not rebuild and
                                      waits for a key frame (set until one is decoded) */
/* bits 7-8: how the 3DS shows the top DS screen (melonDS, with LINK_INPUT_TOP): 0 1:1,
   1 enlarged (320x240), 2 full screen (400x240, stretched) */
#define LINK_INPUT_TOPSIZE_SHIFT 7
#define LINK_INPUT_TOPSIZE_MASK  (3u << LINK_INPUT_TOPSIZE_SHIFT)
#define LINK_INPUT_FASTFWD  512u   /* ZL + ZR held on the 3DS: fast forward meanwhile (Azahar's
                                      turbo, melonDS's fast forward); the game gets neither key */
#define LINK_INPUT_FFMUTE   1024u  /* the 3DS setting: no sound while fast forwarding */
#define LINK_INPUT_MENU     2048u  /* the 3DS Link menu is open and its setting says: pause the
                                      game meanwhile (it goes on when the flag is gone) */

/* Video: the bottom screen is split into tiles of 8x8 RGB565 pixels:
   melonDS sends the DS screen (256x192 = 32x24 tiles), Azahar the 3DS bottom
   screen (320x240 = 40x30 tiles, shown 1:1). Tiles are numbered row by row.
   Each entry starts with a u16: bits 0-10 tile index, bits 13-15 tile type.
     RAW    : 64 u16 pixels, row-major                         (128 bytes)
     SOLID  : 1 u16 colour                                     (2 bytes)
     PAL2   : 2 u16 colours + 8 bytes, 1 bit/pixel, row y = byte y,
              pixel x = bit x                                  (12 bytes)
     PAL4   : 4 u16 colours + 16 bytes, 2 bits/pixel, row y = u16 y (LE),
              pixel x = bits 2x..2x+1                          (24 bytes)
     PAL16  : 16 u16 colours + 32 bytes, 4 bits/pixel, row y = u32 y (LE),
              pixel x = bits 4x..4x+3                          (64 bytes)
     HALF   : 16 u16 pixels (4x4, row-major), each covering 2x2 pixels.
              Lossy quick preview; the exact tile follows later (32 bytes)
     QUARTER: 4 u16 pixels (2x2, row-major), each covering 4x4 pixels.
              Coarsest preview, used only when even HALF does not fit (8 bytes)
     META   : not a tile. Index 0: u32 the PC's time of the picture in ms, as for
              H.264 (the 3DS shows the pictures as evenly paced as they were made).
              Only sent if the 3DS reports LINK_VIDCAP_TILE_TS     (4 bytes)

   Repair without a round trip (only if the 3DS reports LINK_VIDCAP_TILE_RS): after a
   frame's k packets come m packets with magic LINK_TILEPAR_MAGIC: frameId as the frame,
   seq = the seq of the frame's first packet (they have no seq of their own and are not
   confirmed), baseSeq = k << 8 | m << 4 | j, then LINK_FRAME_MAX_BYTES bytes of parity
   row j: Reed-Solomon as for H.264 (linkCauchy(j, i, m)) over the whole packets, header
   included, each zero-padded to LINK_FRAME_MAX_BYTES. A rebuilt packet is used and
   confirmed as if it had arrived.

   Frames: all packets of one update share frameId. `flags` holds the packet
   index within the frame (bits 1-15) and LINK_FRAME_LAST on the final packet.
   baseSeq: all packets before it were confirmed, or were lost and their tiles
   are repeated in this frame. So once every packet from baseSeq to the end of
   this frame has arrived, the 3DS has a consistent picture and may show it. */
#define LINK_TILE_INDEX_MASK 0x07FFu
/* The top screen as tiles too (only if the 3DS reports LINK_VIDCAP_TILE_TOP and asks with
   LINK_INPUT_TOP): bits 11-12 of an entry's u16 say the screen - 0 the bottom one (as
   before), 1 the top screen (left eye), 2 its right eye (3D). The top screen is 400x240 =
   50x30 tiles, numbered row by row, as it looks (not turned). Every frame then starts with
   a META entry index 1: u32 LINK_FRAME_TOP / LINK_FRAME_STEREO / LINK_FRAME_NOBOTTOM - what
   the picture holds. A screen (or eye) that comes newly into it is sent whole in that
   frame. Such frames may have up to LINK_TILE_MAX_PACKETS_TOP packets. */
#define LINK_TILE_SCREEN_SHIFT 11
#define LINK_TILE_SCREEN_MASK  3u
#define LINK_TILE_SCREEN_BOTTOM 0u
#define LINK_TILE_SCREEN_TOP    1u
#define LINK_TILE_SCREEN_RIGHT  2u
#define LINK_TOP_TILES_X    50
#define LINK_TOP_TILES_Y    30
#define LINK_TOP_TILES      (LINK_TOP_TILES_X * LINK_TOP_TILES_Y)
#define LINK_VIDCAP_TILE_TOP 256u   /* tiles: can show the top screen (see above) */
#define LINK_TILE_META_TIME   0     /* META index 0: the time stamp */
#define LINK_TILE_META_LAYOUT 1     /* META index 1: the layout (LINK_FRAME_TOP ...) */
/* Tiles as BC1 (only if the 3DS reports LINK_VIDCAP_TILE_BC1; the PC then sets
   LINK_FRAME_BC1 in the layout META entry): type LINK_TILE_HALF (32 bytes) is then four
   4x4 blocks (top left, top right, bottom left, bottom right), each u16 c0, u16 c1
   (RGB565), u32 indices (pixel i of the block, row by row, in bits 2i..2i+1): 0 = c0,
   1 = c1, 2 = (2*c0 + c1) / 3, 3 = (c0 + 2*c1) / 3 - per channel (5/6/5 bits), rounded
   down. Much closer to the picture than the half resolution, in the same size. */
#define LINK_VIDCAP_TILE_BC1 512u
#define LINK_FRAME_BC1       0x0800u
#define LINK_TILE_TYPE_SHIFT 13
#define LINK_TILE_RAW       0u
#define LINK_TILE_SOLID_T   1u
#define LINK_TILE_PAL2      2u
#define LINK_TILE_PAL4      3u
#define LINK_TILE_PAL16     4u
#define LINK_TILE_HALF      5u
#define LINK_TILE_QUARTER   6u
#define LINK_TILE_META      7u
#define LINK_TILEPAR_MAGIC  0x5054444Du /* "MDTP" */
#define LINK_TILE_MAX_PARITY 15
#define LINK_TILE_MAX_PACKETS 128   /* more packets in a frame: no parity for it */
#define LINK_TILE_MAX_PACKETS_TOP 192   /* the same with LINK_VIDCAP_TILE_TOP */

#define LINK_FRAME_LAST     1u
#define LINK_FRAME_INDEX_SHIFT 1
#define LINK_FRAME_MAGIC    0x52464D4Du /* "MDFR" */
#define LINK_TILES_X        32
#define LINK_TILES_Y        24
#define LINK_TILE_COUNT     (LINK_TILES_X * LINK_TILES_Y)
#define LINK_3DS_TILES_X    40      /* Azahar: the 3DS bottom screen */
#define LINK_3DS_TILES_Y    30
#define LINK_MAX_TILES      (LINK_3DS_TILES_X * LINK_3DS_TILES_Y)
#define LINK_FRAME_MAX_BYTES 1400

/* H.264 bottom screen (New 3DS: hardware decoder). The picture is coded turned by 90
   degrees, 240 wide and 320 high, so that it is laid out like the bottom framebuffer:
   coded pixel (column c, row r) = screen pixel (x = r, y = 239 - c). Baseline profile,
   no B-frames, one slice per frame. Each frame (Annex-B NAL units with start codes) goes
   in packets with a LinkFramePacket header: magic LINK_H264_MAGIC, frameId, seq (for
   receipts, like the tiles), baseSeq = the PC's time of the
   frame in ms (bit 31 clear; 0 = unknown: the 3DS shows it at once instead of evenly paced), entryCount = bytes of data that follow,
   flags = index << LINK_FRAME_INDEX_SHIFT | LINK_FRAME_LAST on the last packet |
   LINK_FRAME_KEY on every packet of a frame that starts with SPS/PPS + IDR. A lost
   packet: the 3DS waits for the next key frame; the PC sends one when it notices (or
   the packet is asked for again first, see LINK_VIDCAP_NACK).
   Repair without a round trip (only if the 3DS reports LINK_VIDCAP_H264_RS): after
   the k data packets come m parity packets (Reed-Solomon, Cauchy matrix over
   GF(256)): parity j = sum over i of linkCauchy(j, i, m) * data i, each data packet
   zero-padded to LINK_H264_PART bytes. Any m lost packets of a frame can be rebuilt.
   A parity packet has baseSeq = LINK_H264_PARITY | k << 8 | m << 4 | j, entryCount =
   the length of the last data packet, flags = (k + j) << LINK_FRAME_INDEX_SHIFT
   (+ KEY), and the seq right after the frame's data packets (+ j). The 3DS confirms
   the seq of a rebuilt packet as if it had arrived. */
#define LINK_H264_PARITY    0x80000000u
#define LINK_VIDCAP_H264    1u
#define LINK_VIDCAP_H264_RS 2u      /* understands the Reed-Solomon parity packets */
#define LINK_VIDCAP_TILE_RS 4u      /* tiles: understands LINK_TILEPAR_MAGIC packets */
#define LINK_VIDCAP_TILE_TS 8u      /* tiles: understands LINK_TILE_META time stamps */
#define LINK_VIDCAP_ECHO    16u     /* measures the input round trip (LINK_ECHO_MAGIC) */
/* Input round trip: for some input packets the PC sends {u32 LINK_ECHO_MAGIC, u32 the
   packet's id} to the 3DS's video port at once; the 3DS measures the time since it sent
   that packet (reported by LINK_CMD_VIDEOSTATS). Only if the 3DS reports LINK_VIDCAP_ECHO.
   Newer PCs add u32 their clock (ms) and u32 (their clock - the time stamp of the newest
   picture, ms): with those the 3DS works out how long after the PC had a picture it shows
   it (round trip / 2 gives the clocks' offset). */
#define LINK_ECHO_MAGIC     0x4F484345u /* "ECHO" */
#define LINK_VIDCAP_TILE_LZ4 32u     /* tiles: understands LINK_FRAMEZ_MAGIC packets */
/* Packed tiles (only if the 3DS reports LINK_VIDCAP_TILE_LZ4): like a LINK_FRAME_MAGIC
   packet, but after the header come a u16 (the entries' size unpacked) and the entries
   packed as one LZ4 block. Lossless; at most LINK_FRAME_MAX_BYTES in all. The parity
   (LINK_TILEPAR_MAGIC) covers the packets as sent, packed. */
#define LINK_FRAMEZ_MAGIC   0x5A46444Du /* "MDFZ" */
/* The same with the packed size too (u16 unpacked size, u16 packed size, then the block):
   a packet rebuilt from parity comes zero-padded to LINK_FRAME_MAX_BYTES, and LZ4 needs
   the exact packed size. Only if the 3DS reports LINK_VIDCAP_TILE_LZ4X. */
#define LINK_VIDCAP_TILE_LZ4X 64u
#define LINK_FRAMEZX_MAGIC  0x5846444Du /* "MDFX" */
#define LINK_H264_MAX_PARITY 15
#define LINK_H264_MAGIC     0x3448444Du /* "MDH4" */
#define LINK_FRAME_KEY      0x8000u
/* The top screen as well (only if the 3DS reports LINK_VIDCAP_TOP and asks with
   LINK_INPUT_TOP): the coded picture is LINK_H264_WIDTH wide and as tall as its parts,
   one after the other, each turned like its framebuffer - the top screen (400 rows; with
   LINK_FRAME_STEREO the left eye, then the right eye, 400 rows each), then the bottom
   screen (320 rows; left out with LINK_FRAME_NOBOTTOM). Set in every packet of such a
   frame; a change of size always starts with a key frame. The packet index then has 11
   bits (flags & 0x0FFF). */
#define LINK_FRAME_TOP      0x4000u
#define LINK_FRAME_STEREO   0x2000u  /* the top screen with both eyes (the 3D slider is up) */
#define LINK_FRAME_NOBOTTOM 0x1000u  /* no bottom screen (it is off on the 3DS) */
#define LINK_H264_TALL      (400 + 320)            /* top + bottom */
#define LINK_H264_MAX_TALL  (400 + 400 + 320)      /* both eyes + bottom */
#define LINK_VIDCAP_TOP     128u     /* H.264: can show the top screen (LINK_FRAME_TOP,
                                        LINK_FRAME_STEREO, LINK_FRAME_NOBOTTOM) */
#define LINK_H264_WIDTH     240
#define LINK_H264_HEIGHT    320
#define LINK_H264_PART      (LINK_FRAME_MAX_BYTES - 20) /* data bytes in every packet but the last */
/* H.264 packets asked for again (NACK), so a lost packet costs a round trip (~5-10 ms)
   instead of a frozen picture until the next key frame. Only when both sides can: the 3DS
   reports LINK_VIDCAP_NACK, and the PC sends u32 LINK_VIDCAP_NACK as the payload of
   LINK_CMD_VIDEOCAPS (older apps ignore the payload, older PCs send none). The 3DS then
   sends LinkVideoNack datagrams from its input port to the PC's input socket (where the
   LinkInputPacket stream goes; told apart by size and magic). The PC sends the packets asked
   for again at once, as they were (same seq, same bytes), from the same socket as the
   picture; it keeps the last few hundred it sent and ignores seqs it no longer has. The 3DS
   holds a frame with a gap open a little (about 3 round trips) before it gives it up; the
   receipts confirm a packet that came again like any other. */
#define LINK_VIDCAP_NACK    1024u
#define LINK_NACK_MAGIC     0x4B43414Eu /* "NACK" */
#define LINK_NACK_TAIL      1u   /* also the packets of frame frameId from seq on (the end of a
                                    frame got lost: how many packets it had is not known) - the
                                    PC sends again only those the 3DS could have had when it
                                    asked (sent a round trip before, or right after the packet
                                    before seq); later ones are still on their way */

typedef struct LINK_PACKED LinkFramePacket
{
    uint32_t magic;
    uint32_t frameId;
    uint32_t seq;          /* increments per packet, for receipts */
    uint32_t baseSeq;      /* show this frame only if every packet from baseSeq
                              up to the frame's last packet has arrived */
    uint16_t entryCount;
    uint16_t flags;
    /* followed by entries */
} LinkFramePacket;

/* 3DS -> PC: H.264 packets to send again (see LINK_VIDCAP_NACK) */
typedef struct LINK_PACKED LinkVideoNack
{
    uint32_t magic;        /* LINK_NACK_MAGIC */
    uint32_t seq;          /* first seq asked for */
    uint32_t mask;         /* bit n: seq + n is asked for (bit 0 = seq itself; may be 0 with
                              LINK_NACK_TAIL) */
    uint32_t frameId;      /* with LINK_NACK_TAIL: the frame whose rest is asked for */
    uint32_t flags;        /* LINK_NACK_* */
} LinkVideoNack;

#if defined(_MSC_VER)
#pragma pack(pop)
#endif

/* GF(256) (polynomial 0x11D) for the H.264 parity packets, the same on both sides */
static uint8_t link_gf_exp[512], link_gf_log[256];
static inline void linkGfInit(void)
{
    if (link_gf_exp[0]) return;
    unsigned x = 1;
    for (int i = 0; i < 255; i++)
    {
        link_gf_exp[i] = (uint8_t)x;
        link_gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; i++) link_gf_exp[i] = link_gf_exp[i - 255];
}
static inline uint8_t linkGfMul(uint8_t a, uint8_t b)
{
    return (a && b) ? link_gf_exp[link_gf_log[a] + link_gf_log[b]] : 0;
}
static inline uint8_t linkGfInv(uint8_t a)
{
    return link_gf_exp[255 - link_gf_log[a]];   /* a != 0 */
}
/* the coefficient of data packet i in parity packet j (m parity packets): Cauchy
   1 / (x_j + y_i) with x_j = j and y_i = m + i, so every square part is invertible */
static inline uint8_t linkCauchy(int j, int i, int m)
{
    return linkGfInv((uint8_t)(j ^ (m + i)));
}

#ifdef __cplusplus
static_assert(sizeof(LinkHeader) == 16, "LinkHeader size");
static_assert(sizeof(LinkInputPacket) == 48, "LinkInputPacket size");
static_assert(sizeof(LinkFindReply) == 60, "LinkFindReply size");
static_assert(sizeof(LinkFramePacket) == 20, "LinkFramePacket size");
static_assert(sizeof(LinkVideoNack) == 20, "LinkVideoNack size");
static_assert(sizeof(LinkStreamBlock) == 12, "LinkStreamBlock size");
static_assert(sizeof(LinkArchiveReq) == 24, "LinkArchiveReq size");
static_assert(sizeof(LinkFormatInfo) == 16, "LinkFormatInfo size");
static_assert(sizeof(LinkArcChunk) == 12, "LinkArcChunk size");
static_assert(sizeof(LinkRomfsReq) == 20, "LinkRomfsReq size");
static_assert(sizeof(LinkArcWriteReq) == 32, "LinkArcWriteReq size");
#endif

#endif
