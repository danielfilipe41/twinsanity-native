// Saves: the memory cards as directories of the host's file system under the platform's per-user data directory
// (%LOCALAPPDATA%\twinsanity on Windows, $XDG_DATA_HOME/twinsanity with ~/.local/share/twinsanity when unset), one
// subdirectory per port and slot, each save a directory named as on the card ("<region><product><save>") with the game's file
// names verbatim inside (icon.sys among them). The host's I/O is synchronous, so an operation only queues and the next Update
// runs it.
#include "platform/saves.h"

#include "platform/mods.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/statvfs.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#if defined(_WIN32)
// The POSIX spellings this file uses, on the CRT: mkdir takes no mode, localtime_r is localtime_s and fsync is _commit
#include <direct.h>
#include <io.h>
#define localtime_r(time, result) localtime_s(result, time)
#define mkdir(path, mode) _mkdir(path)
#define fsync(fd) _commit(fd)
#endif

namespace
{
using Platform::Saves::FileEntry;
using Platform::Saves::Operation;
using Platform::Saves::Result;
using Platform::Saves::StorageInfo;

// A memory card cluster is a kilobyte: a directory takes two of them and one more for every two entries
constexpr u32 ClusterSize = 0x400;
constexpr u32 ClusterShift = 10;
constexpr s32 DirectoryClusters = 2;
// The longest save and file names a write takes are a character shorter, as on the PS2
constexpr u32 SaveNameLimit = 10;
constexpr u32 FileNameLimit = 0x21;
constexpr s32 ResultCount = 12;

char g_Region[8];
char g_Product[16];
Operation g_Operation = Operation::None;
Result g_Results[ResultCount];
StorageInfo g_Info = {Platform::Saves::StorageMemoryCard, 0, 1};

// The cards a player's saves can be on, and the one in use: the ports and slots the console's cards had, the first four of them
constexpr u32 Cards = 4;
u32 g_Card = 0;

// A card's port and slot: its index in the cards' own order
s32 CardPort(u32 card)
{
    return static_cast<s32>(card / 2);
}

s32 CardSlot(u32 card)
{
    return static_cast<s32>(card % 2);
}

// What the queued operation was asked for (the write's data points at the game's buffer, which outlives the queueing)
struct Context
{
    s32 port;
    s32 slot;
    FileEntry* entry;
    s32* kilobytes;
    s32* size;
    const void* data;
    void* buffer;
    s32 dataSize;
    char save[32];
    char file[32];
};
Context g_Context;

void ForgetResults()
{
    for (Result& result : g_Results)
    {
        result = {-1, -1, 0};
    }
}

// The operation ends, how it went kept
void Finish(s32 succeeded, s32 step, s32 error)
{
    g_Results[static_cast<s32>(g_Operation)] = {succeeded, step, error};
    g_Operation = Operation::None;
}

// The base directory all cards live under: %LOCALAPPDATA%\twinsanity on Windows, $XDG_DATA_HOME/twinsanity
// (~/.local/share/twinsanity without it) elsewhere
std::string BasePath()
{
#if defined(_WIN32)
    const char* localAppData = ::getenv("LOCALAPPDATA");
    if (localAppData != nullptr && localAppData[0] != '\0')
    {
        return std::string(localAppData) + "\\twinsanity";
    }

    // No profile (a service's environment): the temp directory, as the other side falls back to /tmp
    char temp[MAX_PATH];
    const DWORD length = ::GetTempPathA(sizeof(temp) - 1, temp);
    if (length != 0 && length < sizeof(temp))
    {
        return std::string(temp, length) + "twinsanity";
    }

    return "twinsanity";
#else
    const char* dataHome = ::getenv("XDG_DATA_HOME");
    if (dataHome != nullptr && dataHome[0] != '\0')
    {
        return std::string(dataHome) + "/twinsanity";
    }

    const char* home = ::getenv("HOME");
    if (home != nullptr && home[0] != '\0')
    {
        return std::string(home) + "/.local/share/twinsanity";
    }

    return "/tmp/twinsanity";
#endif
}

// A mod's id as a folder's name: what a file system takes of it, and no more than one takes
std::string FolderName(const std::string& id)
{
    std::string name;
    for (const char letter : id)
    {
        const bool plain = (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') ||
                           (letter >= '0' && letter <= '9') || letter == '-' || letter == '_';
        name += plain ? letter : '-';
    }
    return name.empty() ? std::string("mod") : name;
}

// The cards' base: a run with no mod is the vanilla one, and a modded run has the cards of the mods that are on -- a folder of
// their own inside the game's own (platform/mods.h), so a modded save never touches the vanilla ones and two lots of mods do
// not load each other's. One mod's folder is named for it; several are named for the first and a digest of the lot in the order
// they apply, so the same mods always find the same cards
std::string CardBasePath()
{
    if (!Platform::Mods::Enabled())
    {
        return BasePath();
    }

    std::string first;
    u32 count = 0;
    u64 digest = 0xcbf29ce484222325ull;
    for (const Platform::Mods::Mod& mod : Platform::Mods::Mods())
    {
        if (!mod.on)
        {
            continue;
        }
        if (count++ == 0)
        {
            first = FolderName(mod.id);
            if (first.size() > 48)
            {
                first.resize(48);
            }
        }
        for (const char letter : mod.id)
        {
            digest ^= static_cast<unsigned char>(letter);
            digest *= 0x100000001b3ull;
        }
        digest ^= '\n';
        digest *= 0x100000001b3ull;
    }

    std::string name = count == 0 ? std::string("on") : first;
    if (count > 1)
    {
        char digestText[16];
        std::snprintf(digestText, sizeof(digestText), "-%06llx",
                      static_cast<unsigned long long>((digest >> 24) & 0xFFFFFFull));
        name += digestText;
    }
    return BasePath() + "/cards-mods/" + name;
}

std::string CardPath(s32 port, s32 slot)
{
    char suffix[32];
    ::snprintf(suffix, sizeof(suffix), "/card%d_%d", port, slot);
    return CardBasePath() + suffix;
}

// A save's directory, as on the card
std::string SavePath(s32 port, s32 slot, const char* save)
{
    return CardPath(port, slot) + "/" + g_Region + g_Product + save;
}

std::string FilePath(s32 port, s32 slot, const char* save, const char* file)
{
    return SavePath(port, slot, save) + "/" + file;
}

// A save or file name the game gives: verbatim, but never a path of its own. An empty name is fine: the game's own save is
// named "" (savemanager.cpp's g_SaveName), its directory the region and product codes alone
bool ValidName(const char* name)
{
    if (::strlen(name) >= 32)
    {
        return false;
    }
    if (::strcmp(name, ".") == 0 || ::strcmp(name, "..") == 0)
    {
        return false;
    }
    return ::strchr(name, '/') == nullptr && ::strchr(name, '\\') == nullptr;
}

bool MakeDirectory(const char* path)
{
    if (::mkdir(path, 0777) == 0 || errno == EEXIST)
    {
        return true;
    }
    return false;
}

// Makes every directory path needs that isn't there yet (its own name left for MakeDirectory): a fresh host has neither the
// base nor its parents
bool MakeDirectories(const std::string& path)
{
    for (std::size_t at = 1; at < path.size(); at++)
    {
        if (path[at] != '/')
        {
            continue;
        }

        if (!MakeDirectory(path.substr(0, at).c_str()))
        {
            return false;
        }
    }

    return true;
}

// The card's free space in kilobytes (the base's filesystem, the root's when nothing's there yet)
s32 FreeKilobytes()
{
#if defined(_WIN32)
    // The card's directory, or the current one when it isn't there yet (the other side's statvfs falls back to / the
    // same way): a directory that doesn't exist has no free space to report, and a save can't be made with none
    ULARGE_INTEGER freeBytes;
    if (!GetDiskFreeSpaceExA(CardBasePath().c_str(), &freeBytes, nullptr, nullptr) &&
        !GetDiskFreeSpaceExA(nullptr, &freeBytes, nullptr, nullptr))
    {
        return 0;
    }
    const u64 freeKilobytes = static_cast<u64>(freeBytes.QuadPart) >> ClusterShift;
#else
    struct statvfs status;
    if (::statvfs(CardBasePath().c_str(), &status) != 0 && ::statvfs("/", &status) != 0)
    {
        return 0;
    }
    const u64 freeBytes = static_cast<u64>(status.f_bavail) * static_cast<u64>(status.f_frsize);
    const u64 freeKilobytes = freeBytes >> ClusterShift;
#endif
    return freeKilobytes > static_cast<u64>(0x7FFFFFFF) ? 0x7FFFFFFF : static_cast<s32>(freeKilobytes);
}

// A file entry's times from the host's: the reserved byte cleared, then second, minute, hour, day, month and the year in 16
// bits, as libmc lays them out
void EntryTimes(u8* stamp, const struct tm& broken)
{
    stamp[0] = 0;
    stamp[1] = static_cast<u8>(broken.tm_sec);
    stamp[2] = static_cast<u8>(broken.tm_min);
    stamp[3] = static_cast<u8>(broken.tm_hour);
    stamp[4] = static_cast<u8>(broken.tm_mday);
    stamp[5] = static_cast<u8>(broken.tm_mon + 1);
    stamp[6] = static_cast<u8>((broken.tm_year + 1900) & 0xFF);
    stamp[7] = static_cast<u8>(((broken.tm_year + 1900) >> 8) & 0xFF);
}

void FillEntry(FileEntry* entry, const char* name, const struct stat& status)
{
    struct tm broken;
    ::localtime_r(&status.st_mtime, &broken);
    EntryTimes(entry->created, broken);
    ::localtime_r(&status.st_mtime, &broken);
    EntryTimes(entry->modified, broken);
    entry->size = static_cast<u32>(status.st_size);
    entry->attributes = 0;
    entry->reserved0 = 0;
    entry->reserved1[0] = 0;
    entry->reserved1[1] = 0;
    // The entry's name is 32 bytes; a longer host name keeps its first 31
    std::size_t length = ::strlen(name);
    if (length >= sizeof(entry->name))
    {
        length = sizeof(entry->name) - 1;
    }
    ::memcpy(entry->name, name, length);
    entry->name[length] = '\0';
}

// A card is a directory, and a directory is only made when there is something to put on it: the game formats both slots as
// it looks for its memory card, and a folder per slot left behind by that is one the player has to tell apart from the one
// holding their save. A formatted card with no saves is what a missing directory already says (MeasureSave reads it as no
// save), so this has nothing to do.
void FormatStep()
{
    Finish(1, 1, 0);
}

void CreateSaveStep()
{
    // The same length limit WriteStep enforces: a save directory this created for a longer name could never be
    // written to, and the game would show a save it cannot use
    if (::strlen(g_Context.save) >= SaveNameLimit || !ValidName(g_Context.save))
    {
        Finish(0, 0, ENAMETOOLONG);
        return;
    }
    if (FreeKilobytes() < DirectoryClusters)
    {
        Finish(0, 0, Platform::Saves::ErrorNotEnoughSpace);
        return;
    }
    // The card root only exists after a format, and fresh hosts never run one (the storage reports formatted): make the
    // parents here so the save directory's mkdir has somewhere to land
    std::string base = CardBasePath();
    std::string card = CardPath(g_Context.port, g_Context.slot);
    std::string path = SavePath(g_Context.port, g_Context.slot, g_Context.save);
    bool made = MakeDirectories(base) && MakeDirectory(base.c_str()) && MakeDirectory(card.c_str()) &&
                MakeDirectory(path.c_str());
    Finish(made ? 1 : 0, made ? 1 : 0, made ? 0 : errno);
}

// The save's files in whole kilobytes, half a kilobyte an entry ("." and ".." among them) and two for the directory. No such
// save measures -1, and the operation succeeds
void MeasureSaveStep()
{
    if (::strlen(g_Context.save) >= SaveNameLimit || !ValidName(g_Context.save))
    {
        Finish(0, 0, ENAMETOOLONG);
        return;
    }
    std::string path = SavePath(g_Context.port, g_Context.slot, g_Context.save);
    DIR* directory = ::opendir(path.c_str());
    if (directory == nullptr)
    {
        *g_Context.kilobytes = -1;
        Finish(1, 1, 0);
        return;
    }
    s32 kilobytes = 0;
    s32 entries = 2;
    while (dirent* found = ::readdir(directory))
    {
        if (::strcmp(found->d_name, ".") == 0 || ::strcmp(found->d_name, "..") == 0)
        {
            continue;
        }
        std::string child = path + "/" + found->d_name;
        struct stat status;
        if (::stat(child.c_str(), &status) == 0)
        {
            kilobytes += static_cast<s32>((static_cast<u32>(status.st_size) + ClusterSize - 1) >> ClusterShift);
        }
        entries++;
    }
    ::closedir(directory);
    *g_Context.kilobytes = kilobytes + (entries - 1) / 2 + DirectoryClusters;
    Finish(1, 1, 0);
}

// The file's size (-1 when it isn't there) and its directory entry
void FindFileStep()
{
    if (::strlen(g_Context.save) >= SaveNameLimit || ::strlen(g_Context.file) >= FileNameLimit ||
        !ValidName(g_Context.save) || !ValidName(g_Context.file))
    {
        Finish(0, 0, ENAMETOOLONG);
        return;
    }
    std::string path = SavePath(g_Context.port, g_Context.slot, g_Context.save);
    DIR* directory = ::opendir(path.c_str());
    if (directory == nullptr)
    {
        Finish(0, 1, ENOENT);
        return;
    }
    bool found = false;
    while (dirent* listed = ::readdir(directory))
    {
        if (::strcmp(listed->d_name, g_Context.file) != 0)
        {
            continue;
        }
        std::string child = path + "/" + listed->d_name;
        struct stat status;
        if (::stat(child.c_str(), &status) == 0)
        {
            if (g_Context.size != nullptr)
            {
                *g_Context.size = static_cast<s32>(status.st_size);
            }
            if (g_Context.entry != nullptr)
            {
                FillEntry(g_Context.entry, listed->d_name, status);
            }
            found = true;
        }
        break;
    }
    ::closedir(directory);
    if (!found && g_Context.size != nullptr)
    {
        *g_Context.size = -1;
    }
    Finish(1, 1, 0);
}

// Into the save's directory, which has to be there; the file is made when it isn't
void WriteStep()
{
    if (::strlen(g_Context.save) >= SaveNameLimit || ::strlen(g_Context.file) >= FileNameLimit ||
        !ValidName(g_Context.save) || !ValidName(g_Context.file))
    {
        Finish(0, 0, ENAMETOOLONG);
        return;
    }
    std::string directory = SavePath(g_Context.port, g_Context.slot, g_Context.save);
    DIR* save = ::opendir(directory.c_str());
    if (save == nullptr)
    {
        Finish(0, 0, Platform::Saves::ErrorNoSave);
        return;
    }
    ::closedir(save);
    // The card's free space bounds the write, as the PS2's would (the host's space is on statvfs)
    if (g_Context.dataSize > 0 &&
        static_cast<s32>(Platform::Saves::FileKilobytes(static_cast<u32>(g_Context.dataSize))) > FreeKilobytes())
    {
        Finish(0, 0, Platform::Saves::ErrorNotEnoughSpace);
        return;
    }
    std::string path = FilePath(g_Context.port, g_Context.slot, g_Context.save, g_Context.file);
    s32 file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (file < 0)
    {
        Finish(0, 0, errno == ENOSPC ? Platform::Saves::ErrorNotEnoughSpace : Platform::Saves::ErrorNoSave);
        return;
    }
    const u8* left = static_cast<const u8*>(g_Context.data);
    s32 remaining = g_Context.dataSize;
    while (remaining > 0)
    {
        ssize_t written = ::write(file, left, static_cast<size_t>(remaining));
        if (written <= 0)
        {
            s32 error = errno == ENOSPC ? Platform::Saves::ErrorNotEnoughSpace : Platform::Saves::ErrorNoSave;
            ::ftruncate(file, 0);
            ::close(file);
            ::unlink(path.c_str());
            Finish(0, 0, error);
            return;
        }
        left += written;
        remaining -= static_cast<s32>(written);
    }
    ::fsync(file);
    ::close(file);
    Finish(1, 1, 0);
}

void ReadStep()
{
    if (!ValidName(g_Context.save) || !ValidName(g_Context.file))
    {
        Finish(0, 0, Platform::Saves::ErrorNoSave);
        return;
    }
    std::string path = FilePath(g_Context.port, g_Context.slot, g_Context.save, g_Context.file);
    s32 file = ::open(path.c_str(), O_RDONLY);
    if (file < 0)
    {
        Finish(0, 0, Platform::Saves::ErrorNoSave);
        return;
    }
    u8* left = static_cast<u8*>(g_Context.buffer);
    s32 remaining = g_Context.dataSize;
    while (remaining > 0)
    {
        ssize_t read = ::read(file, left, static_cast<size_t>(remaining));
        if (read <= 0)
        {
            ::close(file);
            Finish(0, 1, Platform::Saves::ErrorNoSave);
            return;
        }
        left += read;
        remaining -= static_cast<s32>(read);
    }
    ::close(file);
    Finish(1, 1, 0);
}

// The queued operation's synchronous work, run to completion
void RunQueued()
{
    switch (g_Operation)
    {
    case Operation::Format:
        FormatStep();
        break;
    case Operation::CreateSave:
        CreateSaveStep();
        break;
    case Operation::MeasureSave:
        MeasureSaveStep();
        break;
    case Operation::FindFile:
        FindFileStep();
        break;
    case Operation::Read:
        ReadStep();
        break;
    case Operation::Write:
        WriteStep();
        break;
    default:
        break;
    }
}

bool Start(Operation operation, s32 port, s32 slot)
{
    if (g_Operation != Operation::None)
    {
        return false;
    }
    ForgetResults();
    g_Context.port = port;
    g_Context.slot = slot;
    g_Operation = operation;
    return true;
}
}

bool Platform::Saves::Initialise(const char* region, const char* product)
{
    ::snprintf(g_Region, sizeof(g_Region), "%s", region);
    ::snprintf(g_Product, sizeof(g_Product), "%s", product);
    ForgetResults();
    // The cards' directory is made here rather than on the first save: the storage is measured before any is made, and
    // Windows reports a directory that isn't there yet as no space at all
    const std::string base = BasePath();
    MakeDirectories(base);
    MakeDirectory(base.c_str());
    // The empty cards a format used to leave behind are cleared out: rmdir only removes a directory with nothing in it, so a
    // card with a save is never touched
    if (DIR* directories = ::opendir(base.c_str()))
    {
        while (dirent* found = ::readdir(directories))
        {
            const char* name = found->d_name;
            if (::strncmp(name, "card", 4) != 0 || ::strchr(name, '.') != nullptr)
            {
                continue;
            }
            ::rmdir((base + "/" + name).c_str());
        }
        ::closedir(directories);
    }
    return true;
}

Platform::Saves::Operation Platform::Saves::Update(s32 port, s32 slot, StorageInfo* info)
{
    (void)port;
    (void)slot;
    // The game polls the card every frame, and the free space is a statvfs: a system call natively and, on the web, a trip
    // through the page's file system and a string conversion each frame (seen in the web profile). It only changes when a
    // save writes or something outside the game frees or fills the disk, so it is asked again after an operation ran and
    // otherwise every few seconds of polling
    constexpr u32 FreeSpacePolls = 300;
    static u32 pollsSinceFreeSpace = FreeSpacePolls;
    if (g_Operation != Operation::None)
    {
        RunQueued();
        pollsSinceFreeSpace = FreeSpacePolls;
    }
    if (++pollsSinceFreeSpace >= FreeSpacePolls)
    {
        pollsSinceFreeSpace = 0;
        g_Info.freeKilobytes = FreeKilobytes();
    }
    g_Info.formatted = 1;
    if (info != nullptr)
    {
        *info = g_Info;
    }
    return g_Operation;
}

Platform::Saves::Result Platform::Saves::GetResult(Operation operation)
{
    s32 index = static_cast<s32>(operation);
    if (index < 0 || index >= ResultCount)
    {
        return {-1, 0, 0};
    }
    return g_Results[index];
}

bool Platform::Saves::Format(s32 port, s32 slot)
{
    return Start(Operation::Format, port, slot);
}

bool Platform::Saves::CreateSave(s32 port, s32 slot, const char* save)
{
    bool started = Start(Operation::CreateSave, port, slot);
    ::snprintf(g_Context.save, sizeof(g_Context.save), "%s", save);
    return started;
}

bool Platform::Saves::MeasureSave(s32 port, s32 slot, const char* save, s32* kilobytes)
{
    bool started = Start(Operation::MeasureSave, port, slot);
    g_Context.kilobytes = kilobytes;
    ::snprintf(g_Context.save, sizeof(g_Context.save), "%s", save);
    return started;
}

bool Platform::Saves::FindFile(s32 port, s32 slot, const char* file, const char* save, s32* size, FileEntry* entry)
{
    bool started = Start(Operation::FindFile, port, slot);
    g_Context.entry = entry;
    g_Context.size = size;
    ::snprintf(g_Context.save, sizeof(g_Context.save), "%s", save);
    ::snprintf(g_Context.file, sizeof(g_Context.file), "%s", file);
    return started;
}

bool Platform::Saves::Write(s32 port, s32 slot, const char* save, const char* file, const void* data, s32 size)
{
    bool started = Start(Operation::Write, port, slot);
    g_Context.data = data;
    g_Context.dataSize = size;
    ::snprintf(g_Context.save, sizeof(g_Context.save), "%s", save);
    ::snprintf(g_Context.file, sizeof(g_Context.file), "%s", file);
    return started;
}

bool Platform::Saves::Read(s32 port, s32 slot, const char* save, const char* file, void* buffer, s32 size)
{
    bool started = Start(Operation::Read, port, slot);
    g_Context.buffer = buffer;
    g_Context.dataSize = size;
    ::snprintf(g_Context.save, sizeof(g_Context.save), "%s", save);
    ::snprintf(g_Context.file, sizeof(g_Context.file), "%s", file);
    return started;
}

u32 Platform::Saves::FileKilobytes(u32 size)
{
    return (size + ClusterSize - 1) >> ClusterShift;
}

u32 Platform::Saves::SaveBytes(u32 kilobytes, u32 files)
{
    return (kilobytes + (files + 1) / 2 + DirectoryClusters) << ClusterShift;
}

// The saved folder is a folder: nothing waits for it
f32 Platform::Saves::DeviceLatencyScale()
{
    return 0.05f;
}

std::string Platform::Saves::CardsFolder()
{
    return CardBasePath();
}

void Platform::Saves::DataDirectory(char* path, u32 size)
{
    if (path == nullptr || size == 0)
    {
        return;
    }

    ::snprintf(path, size, "%s", BasePath().c_str());
}

u32 Platform::Saves::CardCount()
{
    return Cards;
}

u32 Platform::Saves::Card()
{
    // Read from the settings file when it's first asked for (the save screens open with it, before any other option is read), the
    // file being the one beside the cards
    static bool read = false;
    if (!read)
    {
        read = true;
        const std::string path = BasePath() + "/settings.txt";
        if (std::FILE* file = std::fopen(path.c_str(), "rb"))
        {
            char line[256];
            while (std::fgets(line, sizeof(line), file) != nullptr)
            {
                unsigned card = 0;
                if (std::sscanf(line, "save_card %u", &card) == 1)
                {
                    g_Card = card < Cards ? card : 0;
                }
            }
            std::fclose(file);
        }
    }

    return g_Card;
}

void Platform::Saves::SetCard(u32 card)
{
    g_Card = card < Cards ? card : 0;
}

void Platform::Saves::CardPortSlot(u32 card, s32* port, s32* slot)
{
    if (port != nullptr)
    {
        *port = CardPort(card);
    }
    if (slot != nullptr)
    {
        *slot = CardSlot(card);
    }
}
