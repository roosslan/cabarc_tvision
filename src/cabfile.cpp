// Стандартные заголовки подключаются до fci.h/fdi.h: те определяют
// пустой макрос HUGE, который ломает объявления в <cmath>.
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "cabfile.h"
#include "fsutil.h"

#include <windows.h>
#include <fci.h>
#include <fdi.h>

const char *const kCabCancelled = "Операция отменена";

namespace {

const USHORT kAttrMask = _A_RDONLY | _A_HIDDEN | _A_SYSTEM | _A_ARCH;

// Флаги CFHEADER (спецификация MS-CAB).
const uint16_t kHdrPrevCabinet = 0x0001;
const uint16_t kHdrNextCabinet = 0x0002;
const uint16_t kHdrReservePresent = 0x0004;

// Имена в CAB хранятся либо в UTF-8 (флаг _A_NAME_IS_UTF),
// либо в кодовой странице системы, где архив создавался.
std::string decodeName(const std::string &raw, uint16_t attribs)
{
    std::string name;
    // Имена томов флага не имеют: Cabine пишет их в UTF-8, его и распознаём.
    if ((attribs & _A_NAME_IS_UTF) || fsu::isAscii(raw) || fsu::isValidUtf8(raw))
        name = raw;
    else
        name = fsu::fromCodePage(raw, CP_ACP);
    for (char &c : name)
        if (c == '/')
            c = '\\';
    return name;
}

std::string methodName(uint16_t type)
{
    switch (type & tcompMASK_TYPE)
    {
        case tcompTYPE_NONE:    return "Без сжатия";
        case tcompTYPE_MSZIP:   return "MSZIP";
        case tcompTYPE_QUANTUM: return "Quantum";
        case tcompTYPE_LZX:     return "LZX:" + std::to_string((type >> 8) & 0x1F);
        default:                return "Неизвестный";
    }
}

CompressionSpec specFromType(uint16_t type)
{
    CompressionSpec spec;
    switch (type & tcompMASK_TYPE)
    {
        case tcompTYPE_NONE:
            spec.type = CabCompression::None;
            break;
        case tcompTYPE_MSZIP:
            spec.type = CabCompression::MSZIP;
            break;
        default:
        {
            // Quantum средствами FCI не создаётся: при пересборке используется LZX.
            spec.type = CabCompression::LZX;
            int w = (type & tcompMASK_TYPE) == tcompTYPE_LZX ? (type >> 8) & 0x1F : 21;
            spec.lzxWindow = w < 15 ? 15 : w > 21 ? 21 : w;
            break;
        }
    }
    return spec;
}

TCOMP toTcomp(const CompressionSpec &spec)
{
    switch (spec.type)
    {
        case CabCompression::None:  return tcompTYPE_NONE;
        case CabCompression::MSZIP: return tcompTYPE_MSZIP;
        default:                    return (TCOMP) TCOMPfromLZXWindow(spec.lzxWindow);
    }
}

uint16_t rd16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

bool readExact(FILE *f, void *buf, size_t n)
{
    return fread(buf, 1, n, f) == n;
}

bool readSz(FILE *f, std::string &s)
{
    s.clear();
    for (int i = 0; i < 256; ++i)
    {
        int c = fgetc(f);
        if (c == EOF)
            return false;
        if (c == 0)
            return true;
        s.push_back((char) c);
    }
    return false;
}

INT_PTR openFile(const char *path, int oflag, int pmode)
{
    return _wopen(fsu::sysPath(path).c_str(), oflag | _O_BINARY, pmode);
}

// Начало архива в файле: 0, если файл начинается с "MSCF", либо конец образа
// программы (исполняемого файла PE), если сразу за ним записан CAB.
bool findCabOffset(FILE *f, uint64_t &offset)
{
    char sig[4];
    if (_fseeki64(f, 0, SEEK_SET) != 0 || !readExact(f, sig, 4))
        return false;
    if (memcmp(sig, "MSCF", 4) == 0)
    {
        offset = 0;
        return true;
    }
    if (memcmp(sig, "MZ", 2) != 0)
        return false;

    uint8_t lfanew[4], pe[24];
    if (_fseeki64(f, 0x3C, SEEK_SET) != 0 || !readExact(f, lfanew, 4))
        return false;
    uint32_t peOffset = rd32(lfanew);
    if (_fseeki64(f, peOffset, SEEK_SET) != 0 || !readExact(f, pe, sizeof(pe)) ||
        memcmp(pe, "PE\0\0", 4) != 0)
        return false;
    uint16_t sections = rd16(pe + 6);
    uint16_t optSize = rd16(pe + 20);
    if (_fseeki64(f, (int64_t) peOffset + 24 + optSize, SEEK_SET) != 0)
        return false;
    uint64_t end = 0;
    for (uint16_t i = 0; i < sections; ++i)
    {
        uint8_t sh[40];
        if (!readExact(f, sh, sizeof(sh)))
            return false;
        uint64_t rawSize = rd32(sh + 16), rawPtr = rd32(sh + 20);
        if (rawSize && rawPtr + rawSize > end)
            end = rawPtr + rawSize;
    }
    if (end == 0 || _fseeki64(f, (int64_t) end, SEEK_SET) != 0 || !readExact(f, sig, 4) ||
        memcmp(sig, "MSCF", 4) != 0)
        return false;
    offset = end;
    return true;
}

// Копирует n байт (или до конца файла при n == UINT64_MAX) из одного файла в другой.
bool copyBytes(FILE *from, FILE *to, uint64_t n)
{
    std::vector<char> buf(1 << 20);
    while (n > 0)
    {
        size_t chunk = (size_t) std::min<uint64_t>(n, buf.size());
        size_t got = fread(buf.data(), 1, chunk, from);
        if (got == 0)
            return n == UINT64_MAX && !ferror(from);
        if (fwrite(buf.data(), 1, got, to) != got)
            return false;
        if (n != UINT64_MAX)
            n -= got;
    }
    return true;
}

void applyFileInfo(const std::string &path, USHORT date, USHORT time, USHORT attribs)
{
    std::wstring w = fsu::sysPath(path);
    HANDLE h = CreateFileW(w.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        FILETIME local, utc;
        if (DosDateTimeToFileTime(date, time, &local) && LocalFileTimeToFileTime(&local, &utc))
            SetFileTime(h, nullptr, nullptr, &utc);
        CloseHandle(h);
    }
    DWORD a = attribs & kAttrMask;
    SetFileAttributesW(w.c_str(), a ? a : FILE_ATTRIBUTE_NORMAL);
}

// ---------------------------------------------------------------------------
// FDI: распаковка
// ---------------------------------------------------------------------------

// Дескриптор-«пустышка» для проверки архива: данные никуда не пишутся.
const INT_PTR kNullSink = 0x7FFFFFF0;

struct FdiContext
{
    std::string cabFile;        // полный путь архива в верхнем регистре
    uint64_t cabOffset = 0;     // смещение архива в файле
    std::unordered_set<INT_PTR> shifted;    // дескрипторы, открытые со смещением
    bool cabInfoSeen = false;   // получены сведения о начальном томе FDICopy
    std::string nextName;       // следующий том начального тома (как в заголовке)
    std::string destDir;
    std::unordered_set<std::string> wanted;
    bool all = true;
    bool keepPaths = true;
    std::string base;
    bool test = false;
    Overwrite overwrite = Overwrite::Ask;
    CabProgress *progress = nullptr;
    uint64_t done = 0, total = 0;
    bool cancelled = false;
    std::string error;
    int curFd = -1;
    std::string curPath;
    fsu::TempDir scratch;
    CabResult result;

    INT_PTR copyFile(PFDINOTIFICATION p);
    INT_PTR closeFile(PFDINOTIFICATION p);
};

// У FNWRITE/FNCLOSE нет пользовательского параметра.
FdiContext *g_fdi = nullptr;

FNALLOC(memAlloc) { return malloc(cb); }
FNFREE(memFree) { free(pv); }
// У самораспаковывающегося архива позиции в файле CAB отсчитываются
// от его начала, а не от начала программы-распаковщика.
FNOPEN(fdiOpen)
{
    INT_PTR h = openFile(pszFile, oflag, pmode);
    if (h != -1 && g_fdi && g_fdi->cabOffset && fsu::upper(pszFile) == g_fdi->cabFile)
    {
        _lseeki64((int) h, (int64_t) g_fdi->cabOffset, SEEK_SET);
        g_fdi->shifted.insert(h);
    }
    return h;
}
FNREAD(fdiRead) { return (UINT) _read((int) hf, pv, cb); }

FNWRITE(fdiWrite)
{
    UINT n = hf == kNullSink ? cb : (UINT) _write((int) hf, pv, cb);
    if (n != (UINT) -1 && g_fdi)
    {
        g_fdi->done += n;
        if (g_fdi->progress && !g_fdi->progress->onBytes(g_fdi->done, g_fdi->total))
        {
            g_fdi->cancelled = true;
            return (UINT) -1;
        }
    }
    return n;
}

FNCLOSE(fdiClose)
{
    if (hf == kNullSink)
        return 0;
    if (g_fdi && hf == g_fdi->curFd)
        g_fdi->curFd = -1;
    if (g_fdi)
        g_fdi->shifted.erase(hf);
    return _close((int) hf);
}

FNSEEK(fdiSeek)
{
    if (!g_fdi || !g_fdi->shifted.count(hf))
        return _lseek((int) hf, dist, seektype);
    int64_t base = (int64_t) g_fdi->cabOffset;
    int64_t r = _lseeki64((int) hf, seektype == SEEK_SET ? base + dist : dist, seektype);
    return r == -1 ? -1 : (long) (r - base);
}

INT_PTR FdiContext::copyFile(PFDINOTIFICATION p)
{
    std::string name = decodeName(p->psz1, p->attribs);
    if (!all && !wanted.count(name))
        return 0;
    if (progress && !progress->onFile(name))
    {
        cancelled = true;
        return -1;
    }
    if (test)
        return kNullSink;

    std::string out = cabTargetPath(destDir, name, keepPaths, base);
    if (fsu::dirExists(out))
    {
        error = "Невозможно создать файл: существует директория с тем же именем\n" + out;
        return -1;
    }
    if (fsu::fileExists(out))
    {
        bool replace = overwrite == Overwrite::Always;
        if (overwrite == Overwrite::Ask)
        {
            switch (progress ? progress->askOverwrite(out) : AskResult::Yes)
            {
                case AskResult::Yes:    replace = true; break;
                case AskResult::YesAll: replace = true; overwrite = Overwrite::Always; break;
                case AskResult::No:     replace = false; break;
                case AskResult::NoAll:  replace = false; overwrite = Overwrite::Never; break;
                case AskResult::Cancel: cancelled = true; return -1;
            }
        }
        if (!replace)
        {
            done += (uint32_t) p->cb;
            ++result.skipped;
            return 0;
        }

    }

    std::string dir = fsu::dirName(out);
    if (!fsu::makeDirs(dir))
    {
        error = "Не удалось создать директорию " + dir + "\n" + fsu::lastErrorText();
        return -1;
    }
    if (!scratch.create(dir))
    {
        error = "Не удалось создать временную директорию для " + out + "\n" + fsu::lastErrorText();
        return -1;
    }
    int fd = _wopen(fsu::sysPath(fsu::joinPath(scratch.path, "data")).c_str(), _O_BINARY | _O_CREAT | _O_TRUNC | _O_WRONLY,
                    _S_IREAD | _S_IWRITE);
    if (fd == -1)
    {
        error = "Не удалось создать файл " + out + "\n" + fsu::lastErrorText();
        return -1;
    }
    curFd = fd;
    curPath = out;
    return fd;
}

INT_PTR FdiContext::closeFile(PFDINOTIFICATION p)
{
    if (p->hf != kNullSink)
    {
        int closed = _close((int) p->hf);
        curFd = -1;
        if (closed != 0 || !fsu::moveReplace(fsu::joinPath(scratch.path, "data"), curPath))
        {
            error = "Не удалось записать файл " + curPath + "\n" + fsu::lastErrorText();
            return FALSE;
        }
        scratch.reset();
        applyFileInfo(curPath, p->date, p->time, p->attribs);
        curPath.clear();
    }
    ++result.files;
    return TRUE;
}

FNFDINOTIFY(fdiNotify)
{
    FdiContext &c = *static_cast<FdiContext *>(pfdin->pv);
    switch (fdint)
    {
        case fdintCOPY_FILE:
            return c.copyFile(pfdin);
        case fdintCLOSE_FILE_INFO:
            return c.closeFile(pfdin);
        case fdintCABINET_INFO:
            // Первое уведомление в FDICopy относится к начальному тому: имя
            // его следующего тома (последующие — при заходе за продолжением файла).
            if (!c.cabInfoSeen)
            {
                c.cabInfoSeen = true;
                c.nextName = pfdin->psz1 ? pfdin->psz1 : "";
            }
            return 0;
        case fdintNEXT_CABINET:
            // FDI ищет следующий том в той же директории.
            if (pfdin->fdie != FDIERROR_NONE)
            {
                c.error = "Не найден следующий том архива: " +
                    decodeName(pfdin->psz1 ? pfdin->psz1 : "", 0);
                return -1;
            }
            return 0;
        default:
            return 0;
    }
}

std::string fdiErrorText(int code)
{
    switch (code)
    {
        case FDIERROR_CABINET_NOT_FOUND:        return "Файл архива не найден";
        case FDIERROR_NOT_A_CABINET:            return "Файл не является CAB-архивом";
        case FDIERROR_UNKNOWN_CABINET_VERSION:  return "Неподдерживаемая версия CAB-архива";
        case FDIERROR_CORRUPT_CABINET:          return "Архив повреждён";
        case FDIERROR_ALLOC_FAIL:               return "Недостаточно памяти";
        case FDIERROR_BAD_COMPR_TYPE:           return "Неподдерживаемый метод сжатия";
        case FDIERROR_MDI_FAIL:                 return "Ошибка распаковки данных: архив повреждён";
        case FDIERROR_TARGET_FILE:              return "Ошибка записи распакованного файла";
        case FDIERROR_RESERVE_MISMATCH:         return "Тома архива не согласованы между собой";
        case FDIERROR_WRONG_CABINET:            return "Неверный том многотомного архива";
        case FDIERROR_USER_ABORT:               return kCabCancelled;
        default:                                return "Ошибка распаковки (код " + std::to_string(code) + ")";
    }
}

bool runFdi(const std::string &cabPath, FdiContext &c, std::string &err, CabResult *result)
{
    ERF erf = {};
    HFDI hfdi = FDICreate(memAlloc, memFree, fdiOpen, fdiRead, fdiWrite, fdiClose, fdiSeek,
                          cpuUNKNOWN, &erf);
    if (!hfdi)
    {
        err = "Не удалось инициализировать распаковщик CAB";
        return false;
    }
    std::string name = fsu::baseName(cabPath);
    std::string dir = fsu::withSlash(fsu::dirName(cabPath));
    std::vector<char> nameBuf(name.begin(), name.end()), dirBuf(dir.begin(), dir.end());
    nameBuf.push_back(0);
    dirBuf.push_back(0);
    c.cabFile = fsu::upper(dir + name);

    // FDICopy обрабатывает файлы, перечисленные в одном томе (в следующий том
    // он заходит только за продолжением разорванного файла), поэтому тома
    // многотомного архива проходятся по очереди.
    g_fdi = &c;
    BOOL ok = TRUE;
    for (int volume = 0; volume < 1000; ++volume)
    {
        c.cabInfoSeen = false;
        c.nextName.clear();
        ok = FDICopy(hfdi, nameBuf.data(), dirBuf.data(), 0, fdiNotify, nullptr, &c);
        if (!ok || c.cancelled || !c.error.empty() || c.nextName.empty())
            break;
        std::string next = decodeName(c.nextName, 0);
        if (!fsu::fileExists(dir + next))
        {
            c.error = "Не найден следующий том архива: " + next;
            break;
        }
        nameBuf.assign(next.begin(), next.end());
        nameBuf.push_back(0);
    }
    g_fdi = nullptr;
    FDIDestroy(hfdi);

    // Недописанный файл после ошибки или отмены не оставляется.
    if (c.curFd != -1)
        _close(c.curFd);
    if (result)
        *result = c.result;
    if (c.cancelled)
        err = kCabCancelled;
    else if (!c.error.empty())
        err = c.error;
    else if (!ok)
        err = fdiErrorText(erf.erfOper);
    else
        return true;
    return false;
}

// ---------------------------------------------------------------------------
// FCI: упаковка
// ---------------------------------------------------------------------------

struct FciContext
{
    CabProgress *progress = nullptr;
    uint64_t done = 0, total = 0;
    bool cancelled = false;
    bool utfName = false;
    std::string error;
    // Многотомный архив: тома <volStem>2.cab, <volStem>3.cab... в volDir.
    std::string volStem;
    std::string volDir;
    ULONG volSize = 0;
    std::vector<std::string> volumes;   // созданные тома, кроме первого
};

FNFCIALLOC(fciAlloc) { return malloc(cb); }
FNFCIFREE(fciFree) { free(memory); }

// При многотомной записи FCI получает только имена томов. Его собственные
// рабочие файлы по-прежнему передаются с полными путями.
std::string fciDiskPath(const char *path, const FciContext &c)
{
    if (!c.volDir.empty() && !strpbrk(path, "\\/:"))
        return fsu::joinPath(c.volDir, path);
    return path;
}

FNFCIOPEN(fciOpen)
{
    const auto &c = *static_cast<FciContext *>(pv);
    INT_PTR h = openFile(fciDiskPath(pszFile, c).c_str(), oflag, pmode);
    if (h == -1)
        *err = errno;
    return h;
}

FNFCIREAD(fciRead)
{
    UINT n = (UINT) _read((int) hf, memory, cb);
    if (n != cb)
        *err = errno;
    return n;
}

FNFCIWRITE(fciWrite)
{
    UINT n = (UINT) _write((int) hf, memory, cb);
    if (n != cb)
        *err = errno;
    return n;
}

FNFCICLOSE(fciClose)
{
    int r = _close((int) hf);
    if (r != 0)
        *err = errno;
    return r;
}

FNFCISEEK(fciSeek)
{
    long r = _lseek((int) hf, dist, seektype);
    if (r == -1)
        *err = errno;
    return r;
}

FNFCIDELETE(fciDelete)
{
    const auto &c = *static_cast<FciContext *>(pv);
    int r = _wremove(fsu::sysPath(fciDiskPath(pszFile, c)).c_str());
    if (r != 0)
        *err = errno;
    return r;
}

FNFCIGETTEMPFILE(fciTempFile)
{
    wchar_t dir[MAX_PATH + 1], file[MAX_PATH + 1];
    if (!GetTempPathW(MAX_PATH + 1, dir) || !GetTempFileNameW(dir, L"cab", 0, file))
        return FALSE;
    // FCI создаёт файл сам, нужен только свободный путь.
    DeleteFileW(file);
    std::string s = fsu::narrow(file);
    if ((int) s.size() >= cbTempName)
        return FALSE;
    memcpy(pszTempName, s.c_str(), s.size() + 1);
    return TRUE;
}

FNFCIFILEPLACED(fciFilePlaced) { return 0; }

// Размер тома не ограничен, поэтому переход на следующий том — ошибка.
// Следующий том многотомного архива. Без ограничения размера тома переход
// на следующий том — ошибка.
FNFCIGETNEXTCABINET(fciNextCabinet)
{
    FciContext &c = *static_cast<FciContext *>(pv);
    if (c.volStem.empty())
        return FALSE;
    std::string name = c.volStem + std::to_string(pccab->iCab) + ".cab";
    if (name.size() >= CB_MAX_CABINET_NAME)
        return FALSE;
    memcpy(pccab->szCab, name.c_str(), name.size() + 1);
    pccab->cb = c.volSize;
    c.volumes.push_back(fsu::joinPath(c.volDir, name));
    return TRUE;
}

FNFCISTATUS(fciStatus)
{
    FciContext &c = *static_cast<FciContext *>(pv);
    switch (typeStatus)
    {
        case statusFile:
            c.done += cb2;
            if (c.progress && !c.progress->onBytes(c.done, c.total))
            {
                c.cancelled = true;
                return -1;
            }
            return 0;
        case statusFolder:
            if (c.progress && !c.progress->onBytes(cb1, cb2))
            {
                c.cancelled = true;
                return -1;
            }
            return 0;
        case statusCabinet:
            return (long) cb2;
        default:
            return 0;
    }
}

FNFCIGETOPENINFO(fciOpenInfo)
{
    FciContext &c = *static_cast<FciContext *>(pv);
    std::wstring w = fsu::sysPath(pszName);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad))
    {
        c.error = "Не удалось открыть файл " + std::string(pszName) + "\n" + fsu::lastErrorText();
        *err = ENOENT;
        return -1;
    }
    FILETIME local;
    if (!FileTimeToLocalFileTime(&fad.ftLastWriteTime, &local) ||
        !FileTimeToDosDateTime(&local, pdate, ptime))
    {
        *pdate = (1 << 5) | 1;  // 01.01.1980
        *ptime = 0;
    }
    *pattribs = (USHORT) (fad.dwFileAttributes & kAttrMask);
    if (c.utfName)
        *pattribs |= _A_NAME_IS_UTF;
    int fd = _wopen(w.c_str(), _O_RDONLY | _O_BINARY);
    if (fd == -1)
    {
        c.error = "Не удалось открыть файл " + std::string(pszName) + "\n" + fsu::lastErrorText();
        *err = errno;
        return -1;
    }
    return fd;
}

std::string fciErrorText(const ERF &erf)
{
    switch (erf.erfOper)
    {
        case FCIERR_OPEN_SRC:           return "Не удалось открыть исходный файл";
        case FCIERR_READ_SRC:           return "Ошибка чтения исходного файла";
        case FCIERR_ALLOC_FAIL:         return "Недостаточно памяти";
        case FCIERR_TEMP_FILE:          return "Ошибка работы с временным файлом";
        case FCIERR_BAD_COMPR_TYPE:     return "Неподдерживаемый метод сжатия";
        case FCIERR_CAB_FILE:           return "Ошибка записи файла архива";
        case FCIERR_USER_ABORT:         return kCabCancelled;
        case FCIERR_MCI_FAIL:           return "Ошибка сжатия данных";
        case FCIERR_CAB_FORMAT_LIMIT:   return "Превышено ограничение формата CAB (размер архива до 2 Гб)";
        default:                        return "Ошибка создания архива (код " + std::to_string(erf.erfOper) + ")";
    }
}

std::vector<char> cstr(const std::string &s)
{
    std::vector<char> v(s.begin(), s.end());
    v.push_back(0);
    return v;
}

} // namespace

// ---------------------------------------------------------------------------

// Чтение заголовков одного тома.
static bool cabReadVolume(const std::string &path, CabInfo &info, std::string &err)
{
    info = CabInfo();
    info.path = path;
    FILE *f = _wfopen(fsu::sysPath(path).c_str(), L"rb");
    if (!f)
    {
        err = "Не удалось открыть файл " + path + "\n" + fsu::lastErrorText();
        return false;
    }
    std::unique_ptr<FILE, int (*)(FILE *)> guard(f, fclose);

    const char *const corrupt = "Архив повреждён: неверная структура заголовка";
    uint8_t h[36];
    if (!findCabOffset(f, info.offset) || _fseeki64(f, (int64_t) info.offset, SEEK_SET) != 0 ||
        !readExact(f, h, sizeof(h)) || memcmp(h, "MSCF", 4) != 0)
    {
        err = "Файл не является CAB-архивом";
        return false;
    }
    if (h[25] != 1)
    {
        err = "Неподдерживаемая версия формата CAB: " + std::to_string(h[25]) + "." +
            std::to_string(h[24]);
        return false;
    }
    uint32_t coffFiles = rd32(h + 16);
    uint16_t cFolders = rd16(h + 26);
    uint16_t cFiles = rd16(h + 28);
    uint16_t flags = rd16(h + 30);
    info.setID = rd16(h + 32);
    info.iCabinet = rd16(h + 34);
    info.hasPrev = (flags & kHdrPrevCabinet) != 0;
    info.hasNext = (flags & kHdrNextCabinet) != 0;

    uint8_t cbFolderReserve = 0;
    if (flags & kHdrReservePresent)
    {
        uint8_t r[4];
        if (!readExact(f, r, sizeof(r)) || fseek(f, rd16(r), SEEK_CUR) != 0)
        {
            err = corrupt;
            return false;
        }
        cbFolderReserve = r[2];
    }
    std::string disk;
    if (info.hasPrev && !(readSz(f, info.prevCab) && readSz(f, disk)))
    {
        err = corrupt;
        return false;
    }
    if (info.hasNext && !(readSz(f, info.nextCab) && readSz(f, disk)))
    {
        err = corrupt;
        return false;
    }
    info.prevCab = decodeName(info.prevCab, 0);
    info.nextCab = decodeName(info.nextCab, 0);

    std::vector<uint16_t> types;
    for (uint16_t i = 0; i < cFolders; ++i)
    {
        uint8_t fo[8];
        if (!readExact(f, fo, sizeof(fo)) || fseek(f, cbFolderReserve, SEEK_CUR) != 0)
        {
            err = corrupt;
            return false;
        }
        types.push_back(rd16(fo + 6));
    }

    if (_fseeki64(f, (int64_t) (info.offset + coffFiles), SEEK_SET) != 0)
    {
        err = corrupt;
        return false;
    }
    info.entries.reserve(cFiles);
    for (uint16_t i = 0; i < cFiles; ++i)
    {
        uint8_t fe[16];
        std::string raw;
        if (!readExact(f, fe, sizeof(fe)) || !readSz(f, raw))
        {
            err = corrupt;
            return false;
        }
        CabEntry e;
        e.size = rd32(fe);
        e.folder = rd16(fe + 8);
        e.date = rd16(fe + 10);
        e.time = rd16(fe + 12);
        uint16_t attribs = rd16(fe + 14);
        e.attribs = attribs & (kAttrMask | _A_EXEC);
        e.name = decodeName(raw, attribs);
        e.index = i;
        info.totalSize += e.size;
        info.entries.push_back(std::move(e));
    }

    info.folders = cFolders;
    info.fileSize = fsu::fileSize(path);
    if (types.empty())
        info.method = "—";
    else
    {
        info.method = methodName(types[0]);
        for (uint16_t t : types)
            if (methodName(t) != info.method)
            {
                info.method = "Смешанный";
                break;
            }
        info.compression = specFromType(types[0]);
    }
    return true;
}

bool cabRead(const std::string &path, CabInfo &info, std::string &err)
{
    if (!cabReadVolume(path, info, err))
        return false;
    // Следующие тома многотомного архива лежат рядом. Файл, начатый в
    // предыдущем томе, уже учтён и повторно не добавляется.
    const uint16_t kContinuedFromPrev = 0xFFFD, kContinuedPrevAndNext = 0xFFFF;
    std::string current = path;
    bool hasNext = info.hasNext;
    std::string nextName = info.nextCab;
    uint32_t index = (uint32_t) info.entries.size();
    while (hasNext && info.volumes < 1000)
    {
        std::string next = fsu::joinPath(fsu::dirName(current), nextName);
        CabInfo vol;
        std::string volErr;
        if (!fsu::fileExists(next) || !cabReadVolume(next, vol, volErr))
        {
            info.missingVolume = nextName;
            break;
        }
        for (CabEntry &e : vol.entries)
        {
            if (e.folder == kContinuedFromPrev || e.folder == kContinuedPrevAndNext)
                continue;
            e.index = index++;
            info.totalSize += e.size;
            info.entries.push_back(std::move(e));
        }
        info.fileSize += vol.fileSize;
        info.folders = uint16_t(info.folders + vol.folders);
        ++info.volumes;
        current = next;
        hasNext = vol.hasNext;
        nextName = vol.nextCab;
    }
    return true;
}

std::string cabVolumeName(const std::string &firstVolume, int n)
{
    return fsu::joinPath(fsu::dirName(firstVolume),
                         fsu::stripExt(fsu::baseName(firstVolume)) + std::to_string(n) + ".cab");
}

bool cabHasSignature(const std::string &path, bool sfx)
{
    FILE *f = _wfopen(fsu::sysPath(path).c_str(), L"rb");
    if (!f)
        return false;
    uint64_t offset = 0;
    bool ok = findCabOffset(f, offset) && (sfx || offset == 0);
    fclose(f);
    return ok;
}

std::string cabTargetPath(const std::string &destDir, const std::string &name, bool keepPaths,
                          const std::string &base)
{
    std::string rel = keepPaths ? name : fsu::baseName(name);
    if (keepPaths && !base.empty() && name.size() > base.size() + 1 && name[base.size()] == '\\' &&
        fsu::upper(name.substr(0, base.size())) == fsu::upper(base))
        rel = name.substr(base.size() + 1);
    return fsu::joinPath(destDir, fsu::safeRelPath(rel));
}

bool cabExtract(const std::string &cabPath, const std::string &destDir,
                const std::vector<std::string> &names, bool keepPaths, Overwrite ow,
                CabProgress *progress, std::string &err, CabResult *result,
                const std::string &base)
{
    CabInfo info;
    if (!cabRead(cabPath, info, err))
        return false;
    FdiContext c;
    c.cabOffset = info.offset;
    c.destDir = destDir;
    c.all = names.empty();
    c.wanted.insert(names.begin(), names.end());
    c.keepPaths = keepPaths;
    c.base = base;
    c.overwrite = ow;
    c.progress = progress;
    for (const CabEntry &e : info.entries)
        if (c.all || c.wanted.count(e.name))
            c.total += e.size;
    if (!fsu::makeDirs(destDir))
    {
        err = "Не удалось создать директорию " + destDir + "\n" + fsu::lastErrorText();
        return false;
    }
    return runFdi(cabPath, c, err, result);
}

bool cabTest(const std::string &cabPath, CabProgress *progress, std::string &err,
             CabResult *result)
{
    CabInfo info;
    if (!cabRead(cabPath, info, err))
        return false;
    FdiContext c;
    c.cabOffset = info.offset;
    c.test = true;
    c.progress = progress;
    c.total = info.totalSize;
    return runFdi(cabPath, c, err, result);
}

// Все тома готовы до публикации. При ошибке возвращаем прежние файлы.
static bool publishVolumes(fsu::TempDir &scratch, const std::string &first,
                           const std::string &cabPath, const std::vector<std::string> &volumes,
                           std::string &err)
{
    std::vector<std::string> staged = volumes;
    staged.push_back(first);
    const std::string destDir = fsu::dirName(cabPath);
    fsu::TempDir backupDir;
    if (!backupDir.create(scratch.path))
    {
        err = fsu::lastErrorText();
        return false;
    }
    std::vector<std::pair<std::string, std::string>> backups;
    std::vector<std::string> installed;
    for (const std::string &source : staged)
    {
        std::string dest = source == first ? cabPath : fsu::joinPath(destDir, fsu::baseName(source));
        if (fsu::fileExists(dest))
        {
            std::string backup = fsu::joinPath(backupDir.path, std::to_string(backups.size()));
            if (!fsu::renamePath(dest, backup, err))
                break;
            backups.emplace_back(backup, dest);
        }
        if (!fsu::renamePath(source, dest, err))
            break;
        installed.push_back(dest);
    }
    if (installed.size() == staged.size())
        return true;

    bool restored = true;
    for (const std::string &dest : installed)
        if (!fsu::removeFile(dest))
            restored = false;
    for (auto it = backups.rbegin(); it != backups.rend(); ++it)
    {
        std::string restoreError;
        if (!fsu::renamePath(it->first, it->second, restoreError))
            restored = false;
    }
    if (!restored)
    {
        err += "\nНе удалось полностью восстановить тома. Временная директория: " + scratch.path;
        backupDir.keep();
        scratch.keep();
    }
    return false;
}

bool cabCreate(const std::string &cabPath, const std::vector<CabSource> &filesIn,
               CompressionSpec comp, CabProgress *progress, std::string &err,
               const std::string &prefix, uint64_t volumeSize)
{
    // Одинаковые имена в архиве не допускаются: последний источник заменяет предыдущий.
    std::vector<CabSource> files;
    std::unordered_map<std::string, size_t> byName;
    for (const CabSource &s : filesIn)
    {
        std::string key = fsu::upper(s.nameInCab);
        auto it = byName.find(key);
        if (it != byName.end())
            files[it->second] = s;
        else
        {
            byName.emplace(key, files.size());
            files.push_back(s);
        }
    }
    if (files.empty())
    {
        err = "Нет файлов для помещения в архив";
        return false;
    }
    if (files.size() > 0xFFFF)
    {
        err = "Слишком много файлов: формат CAB допускает не более 65535";
        return false;
    }

    FciContext c;
    c.progress = progress;
    for (const CabSource &s : files)
    {
        if (s.nameInCab.size() >= CB_MAX_FILENAME)
        {
            err = "Слишком длинное имя в архиве:\n" + s.nameInCab;
            return false;
        }
        uint64_t size = fsu::fileSize(s.diskPath);
        if (size >= 0x7FFF8000ull)
        {
            err = "Файл слишком велик для формата CAB (не более 2 Гб):\n" + s.diskPath;
            return false;
        }
        c.total += size;
    }

    bool multi = volumeSize > 0;
    fsu::TempDir scratch;
    if (multi && !scratch.create(fsu::dirName(cabPath)))
    {
        err = "Не удалось создать временную директорию для томов\n" + fsu::lastErrorText();
        return false;
    }
    // Имя первого тома записывается в заголовки следующих.
    std::string tmpPath = multi ? fsu::joinPath(scratch.path, fsu::baseName(cabPath))
                                : cabPath + ".tmp~";
    if (multi && !prefix.empty())
        tmpPath += ".tmp~";
    std::string dir = multi ? std::string() : fsu::withSlash(fsu::dirName(tmpPath));
    std::string name = fsu::baseName(tmpPath);
    if (dir.size() >= CB_MAX_CAB_PATH || name.size() >= CB_MAX_CABINET_NAME)
    {
        err = "Слишком длинный путь к архиву";
        return false;
    }

    // Размер тома ограничен форматом (2 Гб). Первый том самораспаковывающегося
    // архива уменьшается на размер распаковщика, чтобы файл EXE уложился в том.
    const uint64_t kMaxVolume = 0x7FFFFFFF;
    uint64_t firstVolume = std::min(volumeSize, kMaxVolume);
    if (multi && !prefix.empty())
        firstVolume = firstVolume > prefix.size() + kMinVolumeSize ? firstVolume - prefix.size()
                                                                  : kMinVolumeSize;
    if (multi)
    {
        c.volStem = fsu::stripExt(fsu::baseName(cabPath));
        c.volDir = scratch.path;
        c.volSize = (ULONG) std::min(volumeSize, kMaxVolume);
    }

    CCAB ccab;
    memset(&ccab, 0, sizeof(ccab));
    ccab.cb = multi ? (ULONG) firstVolume : 0x7FFFFFFF;
    ccab.cbFolderThresh = 0x7FFFFFFF;
    ccab.iCab = 1;
    ccab.setID = (USHORT) (GetTickCount() & 0xFFFF);
    memcpy(ccab.szCabPath, dir.c_str(), dir.size() + 1);
    memcpy(ccab.szCab, name.c_str(), name.size() + 1);

    ERF erf = {};
    HFCI hfci = FCICreate(&erf, fciFilePlaced, fciAlloc, fciFree, fciOpen, fciRead, fciWrite,
                          fciClose, fciSeek, fciDelete, fciTempFile, &ccab, &c);
    if (!hfci)
    {
        err = fciErrorText(erf);
        return false;
    }

    if (progress)
        progress->onStage("Сжатие файлов");
    TCOMP tcomp = toTcomp(comp);
    bool ok = true;
    for (const CabSource &s : files)
    {
        if (progress && !progress->onFile(s.nameInCab))
        {
            c.cancelled = true;
            ok = false;
            break;
        }
        c.utfName = !fsu::isAscii(s.nameInCab);
        std::vector<char> src = cstr(s.diskPath), dst = cstr(s.nameInCab);
        if (!FCIAddFile(hfci, src.data(), dst.data(), FALSE, fciNextCabinet, fciStatus,
                        fciOpenInfo, tcomp))
        {
            ok = false;
            break;
        }
    }
    if (ok)
    {
        if (progress)
            progress->onStage("Запись архива");
        ok = FCIFlushCabinet(hfci, FALSE, fciNextCabinet, fciStatus) != FALSE;
    }
    FCIDestroy(hfci);

    if (!ok)
    {
        err = c.cancelled ? std::string(kCabCancelled)
            : !c.error.empty() ? c.error
            : fciErrorText(erf);
        fsu::removeFile(tmpPath);
        for (const std::string &v : c.volumes)
            fsu::removeFile(v);
        return false;
    }

    if (!prefix.empty())
    {
        // Самораспаковывающийся архив: программа-распаковщик, за ней CAB.
        std::string sfxPath = multi ? fsu::joinPath(scratch.path, fsu::baseName(cabPath))
                                    : cabPath + ".sfx~";
        FILE *in = _wfopen(fsu::sysPath(tmpPath).c_str(), L"rb");
        FILE *out = _wfopen(fsu::sysPath(sfxPath).c_str(), L"wb");
        bool written = in && out && fwrite(prefix.data(), 1, prefix.size(), out) == prefix.size() &&
                       copyBytes(in, out, UINT64_MAX);
        if (out && fclose(out) != 0)
            written = false;
        if (in)
            fclose(in);
        fsu::removeFile(tmpPath);
        if (!written)
        {
            err = "Не удалось записать архив " + cabPath + "\n" + fsu::lastErrorText();
            fsu::removeFile(sfxPath);
            for (const std::string &v : c.volumes)
                fsu::removeFile(v);
            return false;
        }
        tmpPath = sfxPath;
    }
    if (multi)
        return publishVolumes(scratch, tmpPath, cabPath, c.volumes, err);
    if (!fsu::moveReplace(tmpPath, cabPath))
    {
        err = "Не удалось записать архив " + cabPath + "\n" + fsu::lastErrorText();
        fsu::removeFile(tmpPath);
        return false;
    }
    return true;
}

bool cabUpdate(const std::string &cabPath, const std::vector<std::string> &remove,
               const std::vector<CabSource> &add, CompressionSpec comp,
               CabProgress *progress, std::string &err)
{
    CabInfo info;
    if (!cabRead(cabPath, info, err))
        return false;
    if (info.hasPrev || info.hasNext)
    {
        err = "Изменение многотомных архивов не поддерживается";
        return false;
    }

    std::unordered_set<std::string> drop;
    for (const std::string &n : remove)
        drop.insert(fsu::upper(n));
    for (const CabSource &s : add)
        drop.insert(fsu::upper(s.nameInCab));
    std::vector<std::string> keep;
    for (const CabEntry &e : info.entries)
        if (!drop.count(fsu::upper(e.name)))
            keep.push_back(e.name);

    // Оставшиеся файлы распаковываются во временную директорию
    // и упаковываются заново вместе с добавляемыми.
    std::vector<CabSource> sources;
    std::string tmp;
    if (!keep.empty())
    {
        tmp = fsu::makeTempDir();
        if (tmp.empty())
        {
            err = "Не удалось создать временную директорию";
            return false;
        }
        if (progress)
            progress->onStage("Распаковка существующих файлов");
        if (!cabExtract(cabPath, tmp, keep, true, Overwrite::Always, progress, err))
        {
            fsu::removeTree(tmp);
            return false;
        }
        for (const std::string &n : keep)
            sources.push_back({cabTargetPath(tmp, n, true), n});
    }
    sources.insert(sources.end(), add.begin(), add.end());

    // Программа-распаковщик самораспаковывающегося архива переносится как есть.
    std::string prefix;
    if (info.offset)
    {
        FILE *f = _wfopen(fsu::sysPath(cabPath).c_str(), L"rb");
        prefix.resize((size_t) info.offset);
        bool read = f && readExact(f, &prefix[0], prefix.size());
        if (f)
            fclose(f);
        if (!read)
        {
            err = "Не удалось прочитать файл " + cabPath + "\n" + fsu::lastErrorText();
            if (!tmp.empty())
                fsu::removeTree(tmp);
            return false;
        }
    }

    bool ok = cabCreate(cabPath, sources, comp, progress, err, prefix);
    if (!tmp.empty())
        fsu::removeTree(tmp);
    return ok;
}
