#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Вспомогательные функции для работы с файловой системой Windows.
// Все строки в UTF-8 (так же, как в Turbo Vision); внутри они
// преобразуются в UTF-16 для вызова W-функций Win32.
namespace fsu {

std::wstring widen(const std::string &s);
// Путь для функций файловой системы Windows. Длинный абсолютный путь (от 248
// символов, предел MAX_PATH с запасом для имени файла) получает префикс «\\?\»,
// сетевой — «\\?\UNC\»; без него CreateFile, CreateDirectory и др. такой путь не принимают.
std::wstring sysPath(const std::string &path);
std::string narrow(const std::wstring &s);
std::string fromCodePage(const std::string &s, unsigned codePage);
std::string upper(const std::string &s);
// Сравнение имён как в Проводнике: без учёта регистра, числа по значению.
// Возвращает <0, 0 или >0.
int compareNatural(const std::wstring &a, const std::wstring &b);
bool isAscii(const std::string &s);
bool isValidUtf8(const std::string &s);

bool fileExists(const std::string &path);
bool dirExists(const std::string &path);
bool makeDirs(const std::string &path);
bool removeFile(const std::string &path);
bool removeTree(const std::string &path);
bool moveReplace(const std::string &from, const std::string &to);
void clearReadOnly(const std::string &path);
uint64_t fileSize(const std::string &path);
bool readFile(const std::string &path, std::string &data, uint64_t maxSize);

std::string currentDir();
bool setCurrentDir(const std::string &path);
std::string fullPath(const std::string &path);
std::string joinPath(const std::string &dir, const std::string &name);
std::string dirName(const std::string &path);
std::string baseName(const std::string &path);
std::string extension(const std::string &name);
std::string stripExt(const std::string &name);
std::string withSlash(const std::string &dir);
// Приводит имя из архива к безопасному относительному пути:
// убирает диск, ведущие разделители, компоненты "." и "..".
std::string safeRelPath(const std::string &name);
std::string makeTempDir(const std::string &parent = {});

class TempDir
{
public:
    TempDir() = default;
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
    ~TempDir() { reset(); }

    bool create(const std::string &parent);
    void reset();
    void keep() { path.clear(); }
    std::string path;
};
std::string lastErrorText();

// Сравнение имени с масками вида "*.txt;*.doc" без учёта регистра.
bool wildMatch(const std::string &masks, const std::string &name);

struct DirItem
{
    std::string name;
    bool isDir = false;
    uint64_t size = 0;
    uint16_t date = 0;      // формат MS-DOS, местное время
    uint16_t time = 0;
    uint16_t attribs = 0;   // FILE_ATTRIBUTE_* (младшие биты)
};

// Содержимое директории без "." и ".." (служебные скрытые системные
// объекты пропускаются).
bool listDirectory(const std::string &dir, std::vector<DirItem> &out);
std::vector<std::string> logicalDrives();   // "C:\", "D:\", ...
bool isRootDir(const std::string &dir);
bool isAbsolutePath(const std::string &path);
uint64_t freeSpace(const std::string &dir);
// Ближайшая существующая директория из указанной (иначе текущая).
std::string existingDir(const std::string &dir);

struct FoundFile
{
    std::string path;   // полный путь на диске
    std::string name;   // имя для архива
};

// Раскрывает элемент списка добавления (файл, директорию или маску)
// в список файлов.
bool collectFiles(const std::string &item, bool recurse, bool keepPaths,
                  std::vector<FoundFile> &out, std::string &err);

bool shellOpen(const std::string &path, std::string &err);
std::vector<std::string> commandLineArgs();
std::string exePath();
void printConsole(const std::string &text);   // вывод UTF-8 в консоль
// Заголовок окна консоли и значок программы (ресурс 1) вместо значка conhost.
void setConsoleTitleAndIcon(const std::string &title);
// Удаление файлов и директорий (с содержимым) в корзину либо, при permanent, безвозвратно.
bool recycle(const std::vector<std::string> &paths, std::string &err, bool permanent = false);
// Попадут ли удалённые с тома объекты в корзину: у сетевых и съёмных дисков
// её нет, кроме того, корзина может быть отключена в её свойствах.
bool hasRecycleBin(const std::string &path);
// Переименование файла или директории в пределах тома; существующий объект
// с новым именем не заменяется.
bool renamePath(const std::string &from, const std::string &to, std::string &err);

// Настройки приложения в %APPDATA%\Cabine\cabine.ini.
std::string loadSetting(const std::string &key, const std::string &def);
void saveSetting(const std::string &key, const std::string &value);

} // namespace fsu

namespace fsu {

// Внешний редактор для F4: kind — "vim", "notepad++" или "notepad".
// Возвращает полный путь к программе или пустую строку, если она не найдена
// (vim и notepad ищутся в PATH, Notepad++ — ещё и в Program Files).
std::string findEditor(const std::string &kind);
// Запуск программы в той же консоли с ожиданием завершения.
bool runAndWait(const std::string &commandLine, std::string &err);
// Запуск программы без ожидания.
bool runDetached(const std::string &commandLine, std::string &err);
// Время последнего изменения файла (0, если файла нет).
uint64_t fileWriteTime(const std::string &path);

} // namespace fsu
