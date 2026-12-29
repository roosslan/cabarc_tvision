#include <windows.h>
#include <shellapi.h>
#include <objbase.h>

#include <cstdio>
#include <memory>

#include "fsutil.h"

namespace fsu {

std::wstring widen(const std::string &s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int) s.size(), &w[0], n);
    return w;
}

std::wstring sysPath(const std::string &path)
{
    std::wstring w = widen(path);
    const size_t kShortLimit = 248;
    if (w.size() < kShortLimit || w.compare(0, 4, L"\\\\?\\") == 0)
        return w;
    // Префикс \\?\ отключает разбор пути: путь должен быть полным,
    // без «.», «..» и прямых косых — это делает GetFullPathName.
    DWORD n = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (n == 0)
        return w;
    std::wstring full(n, L'\0');
    n = GetFullPathNameW(w.c_str(), n, &full[0], nullptr);
    full.resize(n);
    if (full.size() >= 3 && full[1] == L':' && full[2] == L'\\')
        return L"\\\\?\\" + full;
    if (full.size() >= 2 && full[0] == L'\\' && full[1] == L'\\')
        return L"\\\\?\\UNC\\" + full.substr(2);
    return w;
}

std::string narrow(const std::wstring &w)
{
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int) w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::string fromCodePage(const std::string &s, unsigned codePage)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(codePage, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(codePage, 0, s.data(), (int) s.size(), &w[0], n);
    return narrow(w);
}

std::string upper(const std::string &s)
{
    std::wstring w = widen(s);
    if (!w.empty())
        CharUpperBuffW(&w[0], (DWORD) w.size());
    return narrow(w);
}

int compareNatural(const std::wstring &a, const std::wstring &b)
{
    int r = CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
                            a.data(), (int) a.size(), b.data(), (int) b.size(),
                            nullptr, nullptr, 0);
    return r == 0 ? a.compare(b) : r - CSTR_EQUAL;
}

bool isAscii(const std::string &s)
{
    for (unsigned char c : s)
        if (c >= 0x80)
            return false;
    return true;
}

bool isValidUtf8(const std::string &s)
{
    return s.empty() ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), nullptr, 0) > 0;
}

static DWORD attributes(const std::string &path)
{
    return GetFileAttributesW(sysPath(path).c_str());
}

bool fileExists(const std::string &path)
{
    DWORD a = attributes(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool dirExists(const std::string &path)
{
    DWORD a = attributes(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool makeDirs(const std::string &path)
{
    if (path.empty() || dirExists(path))
        return true;
    std::string parent = dirName(path);
    if (!parent.empty() && parent != path && !makeDirs(parent))
        return false;
    return CreateDirectoryW(sysPath(path).c_str(), nullptr) ||
        GetLastError() == ERROR_ALREADY_EXISTS;
}

bool removeFile(const std::string &path)
{
    std::wstring w = sysPath(path);
    SetFileAttributesW(w.c_str(), FILE_ATTRIBUTE_NORMAL);
    return DeleteFileW(w.c_str()) != FALSE;
}

bool removeTree(const std::string &path)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(sysPath(joinPath(path, "*")).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..")
                continue;
            std::string child = joinPath(path, narrow(n));
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                // Точки соединения удаляются как ссылки, без захода внутрь.
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                    RemoveDirectoryW(sysPath(child).c_str());
                else
                    removeTree(child);
            }
            else
                removeFile(child);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(sysPath(path).c_str()) != FALSE;
}

bool moveReplace(const std::string &from, const std::string &to)
{
    const std::wstring target = sysPath(to);
    DWORD attrs = GetFileAttributesW(target.c_str());
    bool changed = attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
                   (attrs & FILE_ATTRIBUTE_READONLY) &&
                   SetFileAttributesW(target.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    if (MoveFileExW(sysPath(from).c_str(), target.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH))
        return true;
    DWORD error = GetLastError();
    if (changed)
        SetFileAttributesW(target.c_str(), attrs);
    SetLastError(error);
    return false;
}

void clearReadOnly(const std::string &path)
{
    std::wstring w = sysPath(path);
    DWORD a = GetFileAttributesW(w.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(w.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
}

uint64_t fileSize(const std::string &path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(sysPath(path).c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (uint64_t(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
}

bool readFile(const std::string &path, std::string &data, uint64_t maxSize)
{
    uint64_t size = fileSize(path);
    if (size > maxSize)
        return false;
    FILE *f = _wfopen(sysPath(path).c_str(), L"rb");
    if (!f)
        return false;
    data.resize((size_t) size);
    size_t n = size ? fread(&data[0], 1, data.size(), f) : 0;
    fclose(f);
    data.resize(n);
    return true;
}

std::string currentDir()
{
    DWORD n = GetCurrentDirectoryW(0, nullptr);
    std::wstring w(n, L'\0');
    n = GetCurrentDirectoryW(n, &w[0]);
    w.resize(n);
    return narrow(w);
}

bool setCurrentDir(const std::string &path)
{
    return SetCurrentDirectoryW(widen(path).c_str()) != FALSE;
}

std::string fullPath(const std::string &path)
{
    std::wstring w = widen(path);
    DWORD n = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (n == 0)
        return path;
    std::wstring r(n, L'\0');
    n = GetFullPathNameW(w.c_str(), n, &r[0], nullptr);
    r.resize(n);
    return narrow(r);
}

static bool isSep(char c)
{
    return c == '\\' || c == '/';
}

std::string joinPath(const std::string &dir, const std::string &name)
{
    if (dir.empty())
        return name;
    if (name.empty())
        return dir;
    if (isSep(dir.back()))
        return dir + name;
    return dir + '\\' + name;
}

std::string dirName(const std::string &path)
{
    std::string p = path;
    // Завершающий разделитель не считается отдельным компонентом,
    // кроме корня диска ("C:\").
    while (p.size() > 1 && isSep(p.back()) && !(p.size() == 3 && p[1] == ':'))
        p.pop_back();
    size_t pos = p.find_last_of("\\/");
    if (pos == std::string::npos)
        return (p.size() >= 2 && p[1] == ':') ? p.substr(0, 2) : std::string();
    if (pos == 0)
        return p.substr(0, 1);
    if (pos == 2 && p[1] == ':')
        return p.substr(0, 3);
    return p.substr(0, pos);
}

std::string baseName(const std::string &path)
{
    size_t pos = path.find_last_of("\\/");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

std::string extension(const std::string &name)
{
    std::string base = baseName(name);
    size_t pos = base.rfind('.');
    if (pos == std::string::npos || pos == 0)
        return {};
    return base.substr(pos + 1);
}

std::string stripExt(const std::string &name)
{
    size_t sep = name.find_last_of("\\/");
    size_t pos = name.rfind('.');
    if (pos == std::string::npos || (sep != std::string::npos && pos < sep) ||
        pos == (sep == std::string::npos ? 0 : sep + 1))
        return name;
    return name.substr(0, pos);
}

std::string withSlash(const std::string &dir)
{
    if (dir.empty() || isSep(dir.back()))
        return dir;
    return dir + '\\';
}

std::string safeRelPath(const std::string &name)
{
    std::string result, part;
    auto flush = [&]() {
        if (!part.empty() && part != "." && part != "..")
        {
            // Двоеточие (указание диска) и прочие недопустимые символы.
            for (char &c : part)
                if (c == ':' || c == '*' || c == '?' || c == '"' ||
                    c == '<' || c == '>' || c == '|' || (unsigned char) c < 0x20)
                    c = '_';
            result = joinPath(result, part);
        }
        part.clear();
    };
    size_t start = 0;
    if (name.size() >= 2 && name[1] == ':')
        start = 2;
    for (size_t i = start; i < name.size(); ++i)
    {
        if (isSep(name[i]))
            flush();
        else
            part += name[i];
    }
    flush();
    return result.empty() ? std::string("_") : result;
}

std::string makeTempDir(const std::string &parent)
{
    std::string base = parent;
    if (base.empty())
    {
        wchar_t tmp[MAX_PATH + 1];
        DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
        if (n == 0 || n > MAX_PATH)
            return {};
        base = narrow(tmp);
    }
    for (unsigned i = 0; i < 1000; ++i)
    {
        char suffix[64];
        snprintf(suffix, sizeof(suffix), "Cabine-%lu-%lu",
                 GetCurrentProcessId(), (unsigned long) (GetTickCount() + i));
        std::string dir = joinPath(base, suffix);
        if (CreateDirectoryW(sysPath(dir).c_str(), nullptr))
            return dir;
        if (GetLastError() != ERROR_ALREADY_EXISTS)
            break;
    }
    return {};
}

bool TempDir::create(const std::string &parent)
{
    reset();
    path = makeTempDir(parent.empty() ? "." : parent);
    return !path.empty();
}

void TempDir::reset()
{
    if (!path.empty())
    {
        removeTree(path);
        path.clear();
    }
}

std::string lastErrorText()
{
    DWORD code = GetLastError();
    wchar_t *buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                   FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, (LPWSTR) &buf, 0, nullptr);
    std::string text = buf ? narrow(buf) : "код ошибки " + std::to_string(code);
    if (buf)
        LocalFree(buf);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' ||
                             text.back() == '.' || text.back() == ' '))
        text.pop_back();
    return text;
}

static bool globMatch(const wchar_t *p, const wchar_t *s)
{
    const wchar_t *star = nullptr, *afterStar = nullptr;
    while (*s)
    {
        if (*p == L'?' || (*p != L'*' && *p == *s))
        {
            ++p;
            ++s;
        }
        else if (*p == L'*')
        {
            star = p++;
            afterStar = s;
        }
        else if (star)
        {
            p = star + 1;
            s = ++afterStar;
        }
        else
            return false;
    }
    while (*p == L'*')
        ++p;
    return *p == 0;
}

bool wildMatch(const std::string &masks, const std::string &name)
{
    std::wstring n = widen(upper(name));
    std::string mask;
    auto test = [&]() -> bool {
        while (!mask.empty() && mask.back() == ' ')
            mask.pop_back();
        size_t lead = mask.find_first_not_of(' ');
        std::string m = lead == std::string::npos ? std::string() : mask.substr(lead);
        mask.clear();
        if (m.empty())
            return false;
        if (m == "*" || m == "*.*")
            return true;
        std::wstring wm = widen(upper(m));
        // "*." в Windows означает «имя без расширения».
        if (wm.back() == L'.' && n.find(L'.') == std::wstring::npos)
            return globMatch(wm.c_str(), (n + L'.').c_str());
        return globMatch(wm.c_str(), n.c_str());
    };
    for (char c : masks)
    {
        if (c == ';' || c == ',')
        {
            if (test())
                return true;
        }
        else
            mask += c;
    }
    return test();
}

bool listDirectory(const std::string &dir, std::vector<DirItem> &out)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(sysPath(joinPath(dir, "*")).c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;  // пустой корень диска
    const DWORD hiddenSystem = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
    do
    {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L".." || (fd.dwFileAttributes & hiddenSystem) == hiddenSystem)
            continue;
        DirItem item;
        item.name = narrow(n);
        item.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        item.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        item.attribs = (uint16_t) (fd.dwFileAttributes & 0xFFFF);
        FILETIME local;
        WORD date = 0, time = 0;
        if (FileTimeToLocalFileTime(&fd.ftLastWriteTime, &local) &&
            FileTimeToDosDateTime(&local, &date, &time))
        {
            item.date = date;
            item.time = time;
        }
        out.push_back(std::move(item));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

uint64_t freeSpace(const std::string &dir)
{
    ULARGE_INTEGER avail;
    if (!GetDiskFreeSpaceExW(widen(withSlash(dir)).c_str(), &avail, nullptr, nullptr))
        return 0;
    return avail.QuadPart;
}

std::string existingDir(const std::string &dir)
{
    std::string d = dir.empty() ? currentDir() : fullPath(dir);
    while (!dirExists(d) && !isRootDir(d))
        d = dirName(d);
    return dirExists(d) ? d : currentDir();
}

std::vector<std::string> logicalDrives()
{
    std::vector<std::string> drives;
    wchar_t buf[512];
    DWORD n = GetLogicalDriveStringsW(512, buf);
    if (n > 0 && n < 512)
        for (const wchar_t *p = buf; *p; p += wcslen(p) + 1)
            drives.push_back(narrow(p));
    return drives;
}

bool isRootDir(const std::string &dir)
{
    return dirName(dir) == dir || (dir.size() <= 3 && dir.size() >= 2 && dir[1] == ':');
}

bool isAbsolutePath(const std::string &path)
{
    return (path.size() >= 2 && path[1] == ':') || (!path.empty() && isSep(path[0]));
}

static void walk(const std::string &dir, const std::string &prefix, const std::string &mask,
                 bool recurse, bool keepPaths, std::vector<FoundFile> &out)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(sysPath(joinPath(dir, "*")).c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE)
        return;
    std::vector<std::string> subdirs;
    do
    {
        std::wstring wn = fd.cFileName;
        if (wn == L"." || wn == L"..")
            continue;
        std::string n = narrow(wn);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            // Точки соединения пропускаются, чтобы не уйти в цикл.
            if (recurse && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                subdirs.push_back(n);
        }
        else if (wildMatch(mask, n))
            out.push_back({joinPath(dir, n), keepPaths ? joinPath(prefix, n) : n});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (const std::string &s : subdirs)
        walk(joinPath(dir, s), joinPath(prefix, s), mask, recurse, keepPaths, out);
}

bool collectFiles(const std::string &item, bool recurse, bool keepPaths,
                  std::vector<FoundFile> &out, std::string &err)
{
    std::string path = fullPath(item);
    while (path.size() > 3 && isSep(path.back()))
        path.pop_back();
    if (dirExists(path))
    {
        walk(path, keepPaths ? baseName(path) : std::string(), "*", recurse, keepPaths, out);
        return true;
    }
    std::string mask = baseName(path);
    if (mask.find_first_of("*?") != std::string::npos)
    {
        std::string dir = dirName(path);
        if (!dirExists(dir))
        {
            err = "Не найдена директория: " + dir;
            return false;
        }
        walk(dir, std::string(), mask, recurse, keepPaths, out);
        return true;
    }
    if (fileExists(path))
    {
        out.push_back({path, baseName(path)});
        return true;
    }
    err = "Не найден файл: " + path;
    return false;
}

bool shellOpen(const std::string &path, std::string &err)
{
    static const bool comReady = SUCCEEDED(
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
    (void) comReady;
    std::wstring w = widen(path), dir = widen(dirName(path));
    INT_PTR r = (INT_PTR) ShellExecuteW(nullptr, L"open", w.c_str(), nullptr,
                                        dir.c_str(), SW_SHOWNORMAL);
    if (r > 32)
        return true;
    if (r == SE_ERR_NOASSOC)
        err = "Нет программы, сопоставленной с этим типом файлов";
    else
        err = "Не удалось открыть файл: " + lastErrorText();
    return false;
}

std::vector<std::string> commandLineArgs()
{
    std::vector<std::string> args;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv)
    {
        for (int i = 1; i < argc; ++i)
            args.push_back(narrow(argv[i]));
        LocalFree(argv);
    }
    return args;
}

std::string exePath()
{
    std::wstring buf(MAX_PATH, L'\0');
    for (;;)
    {
        DWORD n = GetModuleFileNameW(nullptr, &buf[0], (DWORD) buf.size());
        if (n < buf.size())
        {
            buf.resize(n);
            return narrow(buf);
        }
        buf.resize(buf.size() * 2);
    }
}

void printConsole(const std::string &text)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode, n;
    std::wstring w = widen(text);
    if (GetConsoleMode(out, &mode))
        WriteConsoleW(out, w.c_str(), (DWORD) w.size(), &n, nullptr);
    else
        WriteFile(out, text.data(), (DWORD) text.size(), &n, nullptr);
}

void setConsoleTitleAndIcon(const std::string &title)
{
    SetConsoleTitleW(widen(title).c_str());
    HWND wnd = GetConsoleWindow();
    if (!wnd)
        return;
    HINSTANCE self = GetModuleHandleW(nullptr);
    HICON iconBig = (HICON) LoadImageW(self, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    HICON iconSmall = (HICON) LoadImageW(self, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                     GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (iconBig)
        SendMessageW(wnd, WM_SETICON, ICON_BIG, (LPARAM) iconBig);
    if (iconSmall)
        SendMessageW(wnd, WM_SETICON, ICON_SMALL, (LPARAM) iconSmall);
}

bool hasRecycleBin(const std::string &path)
{
    wchar_t root[MAX_PATH + 1] = {};
    if (!GetVolumePathNameW(widen(fullPath(path)).c_str(), root, MAX_PATH))
        return false;
    if (root[0] == L'\\' && root[1] == L'\\' && root[2] != L'?')
        return false;   // UNC-путь: сетевой ресурс
    switch (GetDriveTypeW(root))
    {
        case DRIVE_FIXED:
            break;
        default:        // сетевые, съёмные, CD, RAM-диски
            return false;
    }
    SHQUERYRBINFO info = {sizeof(info)};
    if (FAILED(SHQueryRecycleBinW(root, &info)))
        return false;
    // «Уничтожать файлы сразу после удаления, не помещая их в корзину» —
    // параметр NukeOnDelete тома в HKCU\...\Explorer\BitBucket\Volume\{GUID}.
    wchar_t volume[64] = {};
    if (GetVolumeNameForVolumeMountPointW(root, volume, 64))
    {
        // Имя тома вида «\\?\Volume{GUID}», в реестре — только {GUID}.
        std::wstring name = volume;
        size_t open = name.find(L'{'), close = name.find(L'}');
        if (open != std::wstring::npos && close != std::wstring::npos)
        {
            std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\Volume\\" +
                               name.substr(open, close - open + 1);
            DWORD nuke = 0, size = sizeof(nuke);
            if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), L"NukeOnDelete", RRF_RT_REG_DWORD, nullptr, &nuke,
                             &size) == ERROR_SUCCESS &&
                nuke != 0)
                return false;
        }
    }
    return true;
}

bool renamePath(const std::string &from, const std::string &to, std::string &err)
{
    if (MoveFileExW(sysPath(from).c_str(), sysPath(to).c_str(), 0))
        return true;
    err = lastErrorText();
    return false;
}

bool recycle(const std::vector<std::string> &paths, std::string &err, bool permanent)
{
    if (paths.empty())
        return true;
    // Список путей, разделённых нулями, с двумя нулями в конце.
    std::wstring from;
    for (const std::string &p : paths)
    {
        from += widen(fullPath(p));
        from += L'\0';
    }
    from += L'\0';
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = (permanent ? 0 : FOF_ALLOWUNDO) | FOF_NO_UI;
    int r = SHFileOperationW(&op);
    std::string left;
    for (const std::string &p : paths)
        if (fileExists(p) || dirExists(p))
            left += "\n" + p;
    if (r == 0 && !op.fAnyOperationsAborted && left.empty())
        return true;
    err = "Не удалось удалить" + (left.empty() ? std::string(" (код " + std::to_string(r) + ")") : ":" + left);
    return false;
}

static std::wstring settingsFile()
{
    // Директорию настроек можно задать переменной CABINE_SETTINGS_DIR
    // (так тесты интерфейса не трогают настройки пользователя).
    wchar_t buf[MAX_PATH];
    std::string dir;
    DWORD n = GetEnvironmentVariableW(L"CABINE_SETTINGS_DIR", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
        dir = narrow(buf);
    else
    {
        n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
        if (n == 0 || n >= MAX_PATH)
            return {};
        dir = joinPath(narrow(buf), "Cabine");
    }
    makeDirs(dir);
    std::string ini = joinPath(dir, "cabine.ini");
    if (!fileExists(ini))
    {
        // Файл в UTF-16 с BOM: тогда Private Profile API хранит строки в Юникоде.
        if (FILE *f = _wfopen(sysPath(ini).c_str(), L"wb"))
        {
            fputc(0xFF, f);
            fputc(0xFE, f);
            fclose(f);
        }
    }
    return widen(ini);
}

std::string loadSetting(const std::string &key, const std::string &def)
{
    std::wstring ini = settingsFile();
    if (ini.empty())
        return def;
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"Cabine", widen(key).c_str(), widen(def).c_str(),
                             buf, 1024, ini.c_str());
    return narrow(buf);
}

void saveSetting(const std::string &key, const std::string &value)
{
    std::wstring ini = settingsFile();
    if (!ini.empty())
        WritePrivateProfileStringW(L"Cabine", widen(key).c_str(), widen(value).c_str(),
                                   ini.c_str());
}

} // namespace fsu

namespace fsu {

static std::string searchPath(const wchar_t *exe)
{
    wchar_t buf[MAX_PATH];
    DWORD n = SearchPathW(nullptr, exe, nullptr, MAX_PATH, buf, nullptr);
    return n > 0 && n < MAX_PATH ? narrow(buf) : std::string();
}

std::string findEditor(const std::string &kind)
{
    if (kind == "notepad")
        return searchPath(L"notepad.exe");
    if (kind == "notepad++")
    {
        std::string p = searchPath(L"notepad++.exe");
        for (const wchar_t *var : {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432"})
        {
            if (!p.empty())
                break;
            wchar_t dir[MAX_PATH];
            DWORD n = GetEnvironmentVariableW(var, dir, MAX_PATH);
            if (n > 0 && n < MAX_PATH)
            {
                std::string candidate = joinPath(joinPath(narrow(dir), "Notepad++"), "notepad++.exe");
                if (fileExists(candidate))
                    p = candidate;
            }
        }
        return p;
    }
    return searchPath(L"vim.exe");
}

static bool startProcess(const std::string &commandLine, bool wait, std::string &err)
{
    std::wstring cmd = widen(commandLine);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
    {
        err = "Не удалось запустить программу\n" + commandLine + "\n" + lastErrorText();
        return false;
    }
    if (wait)
        WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool runAndWait(const std::string &commandLine, std::string &err)
{
    return startProcess(commandLine, true, err);
}

bool runDetached(const std::string &commandLine, std::string &err)
{
    return startProcess(commandLine, false, err);
}

uint64_t fileWriteTime(const std::string &path)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(sysPath(path).c_str(), GetFileExInfoStandard, &fad))
        return 0;
    return (uint64_t(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
}

} // namespace fsu
