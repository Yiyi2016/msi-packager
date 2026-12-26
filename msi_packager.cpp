#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <oleauto.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kWindowClass[] = L"NativeMsiPackagerWindow";
constexpr UINT kLogMessage = WM_APP + 1;
constexpr UINT kBuildFinishedMessage = WM_APP + 2;
constexpr int kProductNameId = 1001;
constexpr int kVersionId = 1002;
constexpr int kUpgradeCodeId = 1003;
constexpr int kMainExeId = 1004;
constexpr int kLibraryListId = 1005;
constexpr int kOutputMsiId = 1006;
constexpr int kLogId = 1007;
constexpr int kBuildButtonId = 1008;
constexpr int kInstallBasePathId = 1009;
constexpr int kLockInstallPathId = 1010;

HWND g_window = nullptr;
HWND g_productName = nullptr;
HWND g_version = nullptr;
HWND g_upgradeCode = nullptr;
HWND g_mainExe = nullptr;
HWND g_libraryList = nullptr;
HWND g_outputMsi = nullptr;
HWND g_log = nullptr;
HWND g_buildButton = nullptr;
HWND g_installBasePath = nullptr;
HWND g_lockInstallPath = nullptr;
std::vector<fs::path> g_selectedLibraries;
bool g_buildRunning = false;
std::thread g_buildThread;

struct AppError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::wstring widen(const std::string& value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (!size) return L"Unknown error";
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(),
                        static_cast<int>(value.size()), result.data(), size);
    return result;
}

std::string narrow(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (!size) return {};
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(),
                        static_cast<int>(value.size()), result.data(), size,
                        nullptr, nullptr);
    return result;
}

std::wstring formatHr(HRESULT hr) {
    wchar_t buffer[32]{};
    swprintf_s(buffer, L"0x%08lX", static_cast<unsigned long>(hr));
    return buffer;
}

void checkHr(HRESULT hr, const wchar_t* operation) {
    if (FAILED(hr)) {
        throw AppError(narrow(std::wstring(operation) + L" failed (HRESULT " +
                              formatHr(hr) + L")"));
    }
}

class ComApartment {
public:
    ComApartment() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        checkHr(hr, L"CoInitializeEx");
        initialized_ = true;
    }
    ~ComApartment() {
        if (initialized_) CoUninitialize();
    }
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;
private:
    bool initialized_ = false;
};

class Variant {
public:
    VARIANT value;
    Variant() { VariantInit(&value); }
    ~Variant() { VariantClear(&value); }
    Variant(const Variant& other) {
        VariantInit(&value);
        checkHr(VariantCopy(&value, const_cast<VARIANT*>(&other.value)), L"VariantCopy");
    }
    Variant& operator=(const Variant& other) {
        if (this != &other) {
            VariantClear(&value);
            VariantInit(&value);
            checkHr(VariantCopy(&value, const_cast<VARIANT*>(&other.value)), L"VariantCopy");
        }
        return *this;
    }
    Variant(Variant&& other) noexcept : value(other.value) {
        VariantInit(&other.value);
    }
    Variant& operator=(Variant&& other) noexcept {
        if (this != &other) {
            VariantClear(&value);
            value = other.value;
            VariantInit(&other.value);
        }
        return *this;
    }

    static Variant text(const std::wstring& text) {
        Variant result;
        result.value.vt = VT_BSTR;
        result.value.bstrVal = SysAllocStringLen(text.data(),
                                                static_cast<UINT>(text.size()));
        if (!result.value.bstrVal && !text.empty()) {
            throw AppError("Unable to allocate a COM string.");
        }
        return result;
    }
    static Variant integer(LONG number) {
        Variant result;
        result.value.vt = VT_I4;
        result.value.lVal = number;
        return result;
    }
    static Variant dispatch(IDispatch* object) {
        Variant result;
        result.value.vt = VT_DISPATCH;
        result.value.pdispVal = object;
        if (object) object->AddRef();
        return result;
    }
};

DISPID getDispatchId(IDispatch* object, const wchar_t* name) {
    LPOLESTR mutableName = const_cast<LPOLESTR>(name);
    DISPID id = DISPID_UNKNOWN;
    checkHr(object->GetIDsOfNames(IID_NULL, &mutableName, 1, LOCALE_USER_DEFAULT, &id),
            name);
    return id;
}

Variant invoke(IDispatch* object, const wchar_t* name, WORD flags,
               const std::vector<Variant>& arguments = {}, bool propertyPut = false) {
    if (!object) throw AppError("Attempted to call a method on a null COM object.");

    std::vector<VARIANTARG> reversed(arguments.size());
    for (size_t i = 0; i < arguments.size(); ++i) VariantInit(&reversed[i]);
    try {
        for (size_t i = 0; i < arguments.size(); ++i) {
            checkHr(VariantCopy(&reversed[i],
                                const_cast<VARIANT*>(&arguments[arguments.size() - i - 1].value)),
                    name);
        }
    } catch (...) {
        for (auto& item : reversed) VariantClear(&item);
        throw;
    }

    DISPID namedId = DISPID_PROPERTYPUT;
    DISPPARAMS params{};
    params.rgvarg = reversed.empty() ? nullptr : reversed.data();
    params.cArgs = static_cast<UINT>(reversed.size());
    if (propertyPut) {
        params.rgdispidNamedArgs = &namedId;
        params.cNamedArgs = 1;
    }

    Variant result;
    EXCEPINFO exception{};
    UINT argumentError = 0;
    const HRESULT hr = object->Invoke(getDispatchId(object, name), IID_NULL,
                                      LOCALE_USER_DEFAULT, flags, &params,
                                      &result.value, &exception, &argumentError);
    for (auto& item : reversed) VariantClear(&item);
    if (FAILED(hr) && exception.pfnDeferredFillIn) exception.pfnDeferredFillIn(&exception);
    if (FAILED(hr)) {
        std::wstring message = std::wstring(name) + L" failed (HRESULT " +
                               formatHr(hr) + L")";
        if (exception.bstrDescription) message += L": " + std::wstring(exception.bstrDescription);
        if (exception.bstrSource) message += L" [" + std::wstring(exception.bstrSource) + L"]";
        if (hr == DISP_E_TYPEMISMATCH && argumentError < arguments.size()) {
            message += L" (argument " + std::to_wstring(argumentError) + L")";
        }
        if (exception.bstrSource) SysFreeString(exception.bstrSource);
        if (exception.bstrDescription) SysFreeString(exception.bstrDescription);
        if (exception.bstrHelpFile) SysFreeString(exception.bstrHelpFile);
        throw AppError(narrow(message));
    }
    if (exception.bstrSource) SysFreeString(exception.bstrSource);
    if (exception.bstrDescription) SysFreeString(exception.bstrDescription);
    if (exception.bstrHelpFile) SysFreeString(exception.bstrHelpFile);
    return result;
}

IDispatch* asDispatch(Variant& value, const wchar_t* operation) {
    if (value.value.vt != VT_DISPATCH || !value.value.pdispVal) {
        throw AppError(narrow(std::wstring(operation) + L" returned no COM object."));
    }
    IDispatch* object = value.value.pdispVal;
    value.value.vt = VT_EMPTY;
    value.value.pdispVal = nullptr;
    return object;
}

class ComObject {
public:
    explicit ComObject(IDispatch* object = nullptr) : object_(object) {}
    ~ComObject() { if (object_) object_->Release(); }
    ComObject(const ComObject&) = delete;
    ComObject& operator=(const ComObject&) = delete;
    IDispatch* get() const { return object_; }
private:
    IDispatch* object_;
};

std::wstring newGuid() {
    GUID guid{};
    checkHr(CoCreateGuid(&guid), L"CoCreateGuid");
    wchar_t buffer[40]{};
    if (!StringFromGUID2(guid, buffer, static_cast<int>(std::size(buffer)))) {
        throw AppError("Unable to format a GUID.");
    }
    return buffer;
}

std::wstring canonicalGuid(const std::wstring& text) {
    GUID guid{};
    if (FAILED(CLSIDFromString(const_cast<LPOLESTR>(text.c_str()), &guid))) {
        throw AppError("UpgradeCode must be a valid GUID, for example {01234567-89AB-CDEF-0123-456789ABCDEF}.");
    }
    wchar_t buffer[40]{};
    if (!StringFromGUID2(guid, buffer, static_cast<int>(std::size(buffer)))) {
        throw AppError("Unable to format UpgradeCode.");
    }
    return buffer;
}

std::wstring validateVersion(const std::wstring& text) {
    std::array<unsigned long, 3> parts{};
    size_t part = 0;
    size_t start = 0;
    while (start <= text.size() && part < parts.size()) {
        const size_t dot = text.find(L'.', start);
        const size_t end = dot == std::wstring::npos ? text.size() : dot;
        if (end == start) throw AppError("Version must have three numeric parts, such as 1.2.3.");
        unsigned long value = 0;
        for (size_t i = start; i < end; ++i) {
            if (text[i] < L'0' || text[i] > L'9') {
                throw AppError("Version must contain only numeric parts, such as 1.2.3.");
            }
            const unsigned long digit = static_cast<unsigned long>(text[i] - L'0');
            if (value > (65535 - digit) / 10) {
                throw AppError("A version part exceeds the MSI limit.");
            }
            value = value * 10 + digit;
        }
        parts[part++] = value;
        if (dot == std::wstring::npos) {
            start = text.size() + 1;
        } else {
            start = dot + 1;
        }
    }
    if (part != 3 || start <= text.size() || parts[0] > 255 || parts[1] > 255) {
        throw AppError("Version must be major.minor.build; major/minor are 0-255 and build is 0-65535.");
    }
    return text;
}

void validateProductName(const std::wstring& name) {
    if (name.empty()) throw AppError("Enter a software name.");
    if (name.size() > 128) throw AppError("Software name must be 128 characters or fewer.");
    if (name == L"." || name == L"..") throw AppError("Software name is not a valid folder name.");
    if (name.back() == L'.' || name.back() == L' ') {
        throw AppError("Software name cannot end with a period or space.");
    }
    for (wchar_t ch : name) {
        if (ch < 32 || ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
            ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|' ) {
            throw AppError("Software name contains a character that is invalid in an install folder.");
        }
    }
}

std::wstring readControlText(HWND control) {
    const int length = GetWindowTextLengthW(control);
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    GetWindowTextW(control, value.data(), length + 1);
    value.resize(static_cast<size_t>(length));
    return value;
}

void appendLog(const std::wstring& message) {
    if (!g_window) return;
    auto* text = new std::wstring(message + L"\r\n");
    if (!PostMessageW(g_window, kLogMessage, 0, reinterpret_cast<LPARAM>(text))) {
        delete text;
    }
}

struct Input {
    std::wstring productName;
    std::wstring version;
    std::wstring upgradeCode;
    std::wstring installBasePath;
    bool lockInstallPath = false;
    fs::path mainExecutable;
    std::vector<fs::path> libraries;
    fs::path outputMsi;
};

std::wstring escapeFormattedLiteral(const std::wstring& value) {
    std::wstring result;
    for (wchar_t ch : value) {
        if (ch == L'[') {
            result += L"[\\[]";
        } else if (ch == L']') {
            result += L"[\\]]";
        } else {
            result += ch;
        }
    }
    return result;
}

std::wstring makeInstallFolderTarget(const Input& input) {
    size_t first = 0;
    size_t last = input.installBasePath.size();
    while (first < last && iswspace(input.installBasePath[first])) ++first;
    while (last > first && iswspace(input.installBasePath[last - 1])) --last;
    const std::wstring base = input.installBasePath.substr(first, last - first);
    if (base.empty()) {
        throw AppError("Enter a default installation base path.");
    }

    constexpr wchar_t localAppDataToken[] = L"%LOCALAPPDATA%";
    constexpr size_t localAppDataTokenLength =
        std::size(localAppDataToken) - 1;
    std::wstring formattedBase;
    if (base.size() >= localAppDataTokenLength &&
        _wcsnicmp(base.c_str(), localAppDataToken,
                  localAppDataTokenLength) == 0) {
        const std::wstring suffix = base.substr(localAppDataTokenLength);
        if (!suffix.empty() && suffix.front() != L'\\' && suffix.front() != L'/') {
            throw AppError("After %LOCALAPPDATA%, use a path separator or leave the path as-is.");
        }
        for (wchar_t ch : suffix) {
            if (ch == L'%' || ch == L':' || ch == L'"' || ch == L'<' ||
                ch == L'>' || ch == L'|' || ch == L'?' || ch == L'*') {
                throw AppError("The default installation path contains an unsupported character.");
            }
        }
        size_t suffixStart = 0;
        while (suffixStart < suffix.size() &&
               (suffix[suffixStart] == L'\\' || suffix[suffixStart] == L'/')) {
            ++suffixStart;
        }
        std::wstring relative = suffix.substr(suffixStart);
        std::replace(relative.begin(), relative.end(), L'/', L'\\');
        if (!relative.empty()) {
            const fs::path normalized = fs::path(relative).lexically_normal();
            if (normalized.is_absolute() ||
                std::any_of(normalized.begin(), normalized.end(),
                            [](const fs::path& part) {
                                return part == L"." || part == L"..";
                            })) {
                throw AppError("The default path suffix must stay under %LOCALAPPDATA%.");
            }
            relative = normalized.native();
            if (relative == L".") relative.clear();
        }
        formattedBase = L"[LocalAppDataFolder]";
        if (!relative.empty()) {
            formattedBase += L"\\" + escapeFormattedLiteral(relative);
        }
    } else {
        if (base.find(L'%') != std::wstring::npos) {
            throw AppError("Only %LOCALAPPDATA% environment paths are supported; otherwise enter an absolute path.");
        }
        for (wchar_t ch : base) {
            if (ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|' ||
                ch == L'?' || ch == L'*') {
                throw AppError("The default installation path contains an unsupported character.");
            }
        }
        const fs::path absolute(base);
        if (!absolute.is_absolute()) {
            throw AppError("Enter %LOCALAPPDATA% or a full absolute path such as C:\\Apps.");
        }
        formattedBase = escapeFormattedLiteral(absolute.lexically_normal().native());
    }

    if (!formattedBase.empty() && formattedBase.back() != L'\\' &&
        formattedBase.back() != L'/') {
        formattedBase += L'\\';
    }
    const std::wstring target =
        formattedBase + escapeFormattedLiteral(input.productName);
    if (target.size() > 255) {
        throw AppError("The default installation path is too long for an MSI.");
    }
    return target;
}

struct PackagedFile {
    fs::path source;
    fs::path relative;
    std::wstring fileId;
    std::wstring componentId;
    std::wstring componentGuid;
    std::wstring directoryId;
    uint32_t size = 0;
    bool mainExecutable = false;
};

struct ScannedInput {
    std::vector<PackagedFile> files;
    std::map<std::wstring, std::wstring> directories;
    size_t mainFileIndex = 0;
};

bool samePath(const fs::path& left, const fs::path& right) {
    return _wcsicmp(left.native().c_str(), right.native().c_str()) == 0;
}

ScannedInput collectSelectedFiles(const Input& input) {
    std::error_code error;
    const fs::path main = fs::canonical(input.mainExecutable, error);
    if (error || !fs::is_regular_file(main)) {
        throw AppError("The selected main executable does not exist.");
    }
    if (_wcsicmp(main.extension().c_str(), L".exe") != 0) {
        throw AppError("The selected main program must be an .exe file.");
    }

    ScannedInput result;
    std::vector<std::pair<fs::path, bool>> selectedFiles = {{main, true}};
    for (const auto& library : input.libraries) {
        const fs::path absolute = fs::canonical(library, error);
        if (error || !fs::is_regular_file(absolute)) {
            throw AppError(narrow(L"Unable to open selected DLL: " + library.wstring()));
        }
        if (_wcsicmp(absolute.extension().c_str(), L".dll") != 0) {
            throw AppError(narrow(L"Selected link library is not a DLL: " + absolute.wstring()));
        }
        const bool duplicate = std::any_of(selectedFiles.begin(), selectedFiles.end(),
            [&](const auto& selected) { return samePath(selected.first, absolute); });
        if (!duplicate) selectedFiles.emplace_back(absolute, false);
    }

    std::vector<std::wstring> targetNames;
    for (const auto& selected : selectedFiles) {
        const fs::path& absolute = selected.first;
        const std::wstring targetName = absolute.filename().wstring();
        const auto existing = std::find_if(targetNames.begin(), targetNames.end(),
            [&](const std::wstring& name) { return _wcsicmp(name.c_str(), targetName.c_str()) == 0; });
        if (existing != targetNames.end()) {
            throw AppError(narrow(L"Selected files have the same install name: " +
                                  *existing + L" and " + targetName));
        }
        targetNames.push_back(targetName);

        const uintmax_t fileSize = fs::file_size(absolute, error);
        if (error) throw AppError("Unable to read a source file size.");
        if (fileSize > static_cast<uintmax_t>(std::numeric_limits<int32_t>::max())) {
            throw AppError("MSI cannot store a file larger than 2 GB.");
        }
        PackagedFile file;
        file.source = absolute;
        file.relative = absolute.filename();
        file.size = static_cast<uint32_t>(fileSize);
        file.mainExecutable = selected.second;
        result.files.push_back(std::move(file));
    }
    if (result.files.empty()) throw AppError("Select at least one executable or DLL.");
    if (result.files.size() > 32767) throw AppError("This package exceeds the MSI file-count limit.");

    std::sort(result.files.begin(), result.files.end(),
              [](const PackagedFile& a, const PackagedFile& b) {
                  return a.relative.native() < b.relative.native();
              });

    uint64_t combinedSize = 0;
    for (size_t i = 0; i < result.files.size(); ++i) {
        auto& file = result.files[i];
        file.fileId = L"F" + std::to_wstring(i + 1);
        file.componentId = L"C" + std::to_wstring(i + 1);
        file.componentGuid = newGuid();
        combinedSize += file.size;
        if (file.mainExecutable) result.mainFileIndex = i;
        file.directoryId = L"INSTALLFOLDER";
    }
    if (combinedSize > static_cast<uint64_t>(65535) * 32768) {
        throw AppError("The source files exceed the size supported by a single MSI cabinet.");
    }
    return result;
}

void putU16(std::ostream& output, uint16_t value) {
    const char bytes[2] = {static_cast<char>(value & 0xff),
                           static_cast<char>((value >> 8) & 0xff)};
    output.write(bytes, sizeof(bytes));
}

void putU32(std::ostream& output, uint32_t value) {
    const char bytes[4] = {static_cast<char>(value & 0xff),
                           static_cast<char>((value >> 8) & 0xff),
                           static_cast<char>((value >> 16) & 0xff),
                           static_cast<char>((value >> 24) & 0xff)};
    output.write(bytes, sizeof(bytes));
}

void writeCabinet(const std::vector<PackagedFile>& files, const fs::path& cabinetPath) {
    uint64_t totalSize = 0;
    uint64_t fileTableBytes = 0;
    for (const auto& file : files) {
        totalSize += file.size;
        fileTableBytes += 16 + file.fileId.size() + 1;
    }
    const uint64_t blockCount = totalSize == 0 ? 0 : (totalSize + 32767) / 32768;
    if (blockCount > 65535 || 44 + fileTableBytes + totalSize + blockCount * 8 >
                                  std::numeric_limits<uint32_t>::max()) {
        throw AppError("The generated CAB would exceed the Windows cabinet format limits.");
    }

    std::ofstream output(cabinetPath, std::ios::binary | std::ios::trunc);
    if (!output) throw AppError("Unable to create the temporary CAB file.");

    const uint32_t filesOffset = 44;
    const uint32_t dataOffset = static_cast<uint32_t>(filesOffset + fileTableBytes);
    const uint32_t cabinetSize = static_cast<uint32_t>(
        dataOffset + totalSize + blockCount * 8);

    // CFHEADER: one folder, no reserve fields, no previous/next cabinet, and no compression.
    output.write("MSCF", 4);
    putU32(output, 0);
    putU32(output, cabinetSize);
    putU32(output, 0);
    putU32(output, filesOffset);
    putU32(output, 0);
    output.put(3);
    output.put(1);
    putU16(output, 1);
    putU16(output, static_cast<uint16_t>(files.size()));
    putU16(output, 0);
    putU16(output, 1);
    putU16(output, 0);

    // CFFOLDER points to the first CFDATA block; all files share this folder.
    putU32(output, dataOffset);
    putU16(output, static_cast<uint16_t>(blockCount));
    putU16(output, 0);

    uint32_t folderOffset = 0;
    for (const auto& file : files) {
        putU32(output, file.size);
        putU32(output, folderOffset);
        putU16(output, 0);
        // DOS date 0x0021 is 1980-01-01; a zero date is rejected by Windows Installer.
        putU16(output, 0x0021);
        putU16(output, 0);
        putU16(output, 0x20);
        const std::string id = narrow(file.fileId);
        output.write(id.data(), static_cast<std::streamsize>(id.size()));
        output.put('\0');
        folderOffset += file.size;
    }

    std::array<char, 32768> block{};
    size_t used = 0;
    auto flushBlock = [&]() {
        if (used == 0) return;
        putU32(output, 0); // A zero checksum tells CAB readers not to validate this block.
        putU16(output, static_cast<uint16_t>(used));
        putU16(output, static_cast<uint16_t>(used));
        output.write(block.data(), static_cast<std::streamsize>(used));
        used = 0;
    };

    for (const auto& file : files) {
        std::ifstream input(file.source, std::ios::binary);
        if (!input) throw AppError(narrow(L"Unable to open source file: " + file.source.wstring()));
        uint32_t remaining = file.size;
        while (remaining) {
            const size_t amount = std::min<size_t>(block.size() - used, remaining);
            input.read(block.data() + used, static_cast<std::streamsize>(amount));
            if (input.gcount() != static_cast<std::streamsize>(amount)) {
                throw AppError(narrow(L"A source file changed while packaging: " +
                                      file.source.wstring()));
            }
            used += amount;
            remaining -= static_cast<uint32_t>(amount);
            if (used == block.size()) flushBlock();
        }
        char extra = 0;
        if (input.get(extra)) {
            throw AppError(narrow(L"A source file grew while packaging: " +
                                  file.source.wstring()));
        }
    }
    flushBlock();
    output.flush();
    if (!output) throw AppError("Failed while writing the temporary CAB.");
}

struct Cell {
    std::variant<std::monostate, std::wstring, int32_t> value;
    Cell() = default;
    Cell(const wchar_t* text) : value(std::wstring(text)) {}
    Cell(const std::wstring& text) : value(text) {}
    Cell(int32_t number) : value(number) {}
};

std::wstring placeholders(size_t count) {
    std::wstring result;
    for (size_t i = 0; i < count; ++i) {
        if (i) result += L",";
        result += L"?";
    }
    return result;
}

void executeView(IDispatch* database, const std::wstring& sql,
                 IDispatch* record = nullptr) {
    Variant viewValue = invoke(database, L"OpenView", DISPATCH_METHOD,
                               {Variant::text(sql)});
    ComObject view(asDispatch(viewValue, L"OpenView"));
    if (record) {
        invoke(view.get(), L"Execute", DISPATCH_METHOD,
               {Variant::dispatch(record)});
    } else {
        invoke(view.get(), L"Execute", DISPATCH_METHOD);
    }
    invoke(view.get(), L"Close", DISPATCH_METHOD);
}

void setRecordString(IDispatch* record, LONG field, const std::wstring& text) {
    invoke(record, L"StringData", DISPATCH_PROPERTYPUT,
           {Variant::integer(field), Variant::text(text)}, true);
}

void setRecordInteger(IDispatch* record, LONG field, LONG value) {
    invoke(record, L"IntegerData", DISPATCH_PROPERTYPUT,
           {Variant::integer(field), Variant::integer(value)}, true);
}

void createTable(IDispatch* database, const std::wstring& schema) {
    executeView(database, schema);
}

void insertRow(IDispatch* database, IDispatch* installer, const std::wstring& table,
               const std::vector<std::wstring>& columns, const std::vector<Cell>& cells) {
    if (columns.size() != cells.size()) throw AppError("Internal table row width mismatch.");
    std::wstring sql = L"INSERT INTO `" + table + L"` (";
    for (size_t i = 0; i < columns.size(); ++i) {
        if (i) sql += L",";
        sql += L"`" + columns[i] + L"`";
    }
    sql += L") VALUES (" + placeholders(columns.size()) + L")";

    Variant recordValue = invoke(installer, L"CreateRecord", DISPATCH_METHOD,
                                 {Variant::integer(static_cast<LONG>(cells.size()))});
    ComObject record(asDispatch(recordValue, L"CreateRecord"));
    for (size_t i = 0; i < cells.size(); ++i) {
        if (std::holds_alternative<std::wstring>(cells[i].value)) {
            const auto& text = std::get<std::wstring>(cells[i].value);
            if (!text.empty()) {
                setRecordString(record.get(), static_cast<LONG>(i + 1), text);
            }
        } else if (std::holds_alternative<int32_t>(cells[i].value)) {
            setRecordInteger(record.get(), static_cast<LONG>(i + 1),
                             std::get<int32_t>(cells[i].value));
        }
    }
    executeView(database, sql, record.get());
}

void addInstallerDialogs(IDispatch* database, IDispatch* installer,
                         bool lockInstallPath) {
    auto addDialog = [&](const std::wstring& name, int32_t width, int32_t height,
                         int32_t attributes, const std::wstring& title,
                         const std::wstring& first, const std::wstring& defaultControl,
                         const std::wstring& cancelControl) {
        insertRow(database, installer, L"Dialog",
                  {L"Dialog", L"HCentering", L"VCentering", L"Width", L"Height",
                   L"Attributes", L"Title", L"Control_First", L"Control_Default",
                   L"Control_Cancel"},
                  {Cell(name), Cell(50), Cell(50), Cell(width), Cell(height),
                   Cell(attributes), Cell(title), Cell(first), Cell(defaultControl),
                   Cell(cancelControl)});
    };
    auto addBoundControl = [&](const std::wstring& dialog, const std::wstring& name,
                               const std::wstring& type, int32_t x, int32_t y,
                               int32_t width, int32_t height, int32_t attributes,
                               const std::wstring& property, const std::wstring& text,
                               const std::wstring& next) {
        insertRow(database, installer, L"Control",
                  {L"Dialog_", L"Control", L"Type", L"X", L"Y", L"Width",
                   L"Height", L"Attributes", L"Property", L"Text",
                   L"Control_Next", L"Help"},
                  {Cell(dialog), Cell(name), Cell(type), Cell(x), Cell(y),
                   Cell(width), Cell(height), Cell(attributes),
                   property.empty() ? Cell() : Cell(property), Cell(text),
                   next.empty() ? Cell() : Cell(next), Cell()});
    };
    auto addControl = [&](const std::wstring& dialog, const std::wstring& name,
                          const std::wstring& type, int32_t x, int32_t y,
                          int32_t width, int32_t height, int32_t attributes,
                          const std::wstring& text, const std::wstring& next) {
        addBoundControl(dialog, name, type, x, y, width, height, attributes,
                        L"", text, next);
    };
    auto addButton = [&](const std::wstring& dialog, const std::wstring& name,
                         int32_t x, int32_t y, const std::wstring& text,
                         const std::wstring& next) {
        addControl(dialog, name, L"PushButton", x, y, 60, 18, 3, text, next);
    };
    auto addEvent = [&](const std::wstring& dialog, const std::wstring& control,
                        const std::wstring& event, const std::wstring& argument) {
        insertRow(database, installer, L"ControlEvent",
                  {L"Dialog_", L"Control_", L"Event", L"Argument",
                   L"Condition", L"Ordering"},
                  {Cell(dialog), Cell(control), Cell(event), Cell(argument),
                   Cell(L"1"), Cell(1)});
    };

    addDialog(L"WelcomeDlg", 370, 270, 3, L"[ProductName] 安装向导",
              L"Next", L"Next", L"Cancel");
    addControl(L"WelcomeDlg", L"WelcomeTitle", L"Text", 20, 18, 330, 24, 3,
               L"欢迎使用 [ProductName] 安装向导", L"");
    addControl(L"WelcomeDlg", L"WelcomeText", L"Text", 20, 62, 330, 72, 3,
               L"安装向导将引导你完成 [ProductName] 的安装。单击“下一步”继续。", L"");
    addControl(L"WelcomeDlg", L"WelcomeNote", L"Text", 20, 154, 330, 35, 3,
               lockInstallPath ? L"此安装包已禁止修改安装路径。"
                               : L"可在下一步修改安装路径。", L"");
    addButton(L"WelcomeDlg", L"Next", 230, 239, L"下一步(&N) >", L"Cancel");
    addButton(L"WelcomeDlg", L"Cancel", 300, 239, L"取消", L"Next");
    addEvent(L"WelcomeDlg", L"Next", L"NewDialog", L"InstallDirDlg");
    addEvent(L"WelcomeDlg", L"Cancel", L"EndDialog", L"Exit");

    addDialog(L"InstallDirDlg", 370, 270, 3, L"安装位置",
              L"Back", L"Next", L"Cancel");
    addControl(L"InstallDirDlg", L"FolderTitle", L"Text", 20, 18, 330, 24, 3,
               L"选择安装位置", L"");
    addControl(L"InstallDirDlg", L"FolderDescription", L"Text", 20, 62, 330, 48, 3,
               lockInstallPath ? L"[ProductName] 将安装到以下固定文件夹："
                               : L"[ProductName] 将安装到以下文件夹：", L"");
    addBoundControl(L"InstallDirDlg", L"InstallPath", L"PathEdit", 20, 116,
                    330, 24, lockInstallPath ? 1 : 3, L"INSTALLFOLDER", L"", L"Next");
    addControl(L"InstallDirDlg", L"FolderNote", L"Text", 20, 165, 330, 34, 3,
               lockInstallPath ? L"安装路径已锁定，无法更改。"
                               : L"可直接编辑完整路径，然后单击“下一步”继续。", L"");
    addButton(L"InstallDirDlg", L"Back", 160, 239, L"< 上一步(&B)", L"InstallPath");
    addButton(L"InstallDirDlg", L"Next", 230, 239, L"下一步(&N) >", L"Cancel");
    addButton(L"InstallDirDlg", L"Cancel", 300, 239, L"取消", L"Back");
    addEvent(L"InstallDirDlg", L"Back", L"NewDialog", L"WelcomeDlg");
    addEvent(L"InstallDirDlg", L"Next", L"NewDialog", L"ReadyDlg");
    addEvent(L"InstallDirDlg", L"Cancel", L"EndDialog", L"Exit");

    addDialog(L"ReadyDlg", 370, 270, 3, L"准备安装",
              L"Back", L"Install", L"Cancel");
    addControl(L"ReadyDlg", L"ReadyTitle", L"Text", 20, 18, 330, 24, 3,
               L"已准备好安装 [ProductName]", L"");
    addControl(L"ReadyDlg", L"ReadyText", L"Text", 20, 62, 330, 72, 3,
               L"单击“安装”开始安装。若要检查设置，请单击“上一步”。", L"");
    addControl(L"ReadyDlg", L"ReadyPath", L"Text", 20, 150, 330, 36, 3,
               L"安装位置：[INSTALLFOLDER]", L"");
    addButton(L"ReadyDlg", L"Back", 160, 239, L"< 上一步(&B)", L"Install");
    addButton(L"ReadyDlg", L"Install", 230, 239, L"安装(&I)", L"Cancel");
    addButton(L"ReadyDlg", L"Cancel", 300, 239, L"取消", L"Back");
    addEvent(L"ReadyDlg", L"Back", L"NewDialog", L"InstallDirDlg");
    addEvent(L"ReadyDlg", L"Install", L"EndDialog", L"Return");
    addEvent(L"ReadyDlg", L"Cancel", L"EndDialog", L"Exit");

    addDialog(L"ProgressDlg", 370, 120, 17, L"正在安装 [ProductName]",
              L"ProgressBar", L"", L"");
    addControl(L"ProgressDlg", L"ProgressTitle", L"Text", 20, 16, 330, 22, 3,
               L"正在安装 [ProductName]，请稍候。", L"");
    addControl(L"ProgressDlg", L"ActionText", L"Text", 20, 49, 330, 18, 3,
               L"准备安装...", L"");
    addControl(L"ProgressDlg", L"ProgressBar", L"ProgressBar", 20, 73, 330, 16, 3,
               L"", L"");
    addControl(L"ProgressDlg", L"ActionData", L"Text", 20, 94, 330, 18, 3,
               L"", L"");
    insertRow(database, installer, L"EventMapping",
              {L"Dialog_", L"Control_", L"Event", L"Attribute"},
              {Cell(L"ProgressDlg"), Cell(L"ProgressBar"), Cell(L"SetProgress"),
               Cell(L"Progress")});
    insertRow(database, installer, L"EventMapping",
              {L"Dialog_", L"Control_", L"Event", L"Attribute"},
              {Cell(L"ProgressDlg"), Cell(L"ActionText"), Cell(L"ActionText"),
               Cell(L"Text")});
    insertRow(database, installer, L"EventMapping",
              {L"Dialog_", L"Control_", L"Event", L"Attribute"},
              {Cell(L"ProgressDlg"), Cell(L"ActionData"), Cell(L"ActionData"),
               Cell(L"Text")});

    addDialog(L"ExitDialog", 370, 270, 3, L"安装完成",
              L"Finish", L"Finish", L"Finish");
    addControl(L"ExitDialog", L"SuccessTitle", L"Text", 20, 18, 330, 28, 3,
               L"安装成功", L"");
    addControl(L"ExitDialog", L"SuccessText", L"Text", 20, 66, 330, 60, 3,
               L"[ProductName] 已成功安装。现在可以使用桌面或开始菜单快捷方式启动程序。", L"");
    addButton(L"ExitDialog", L"Finish", 300, 239, L"完成(&F)", L"");
    addEvent(L"ExitDialog", L"Finish", L"EndDialog", L"Exit");

    addDialog(L"UserExit", 370, 180, 3, L"安装已取消",
              L"Close", L"Close", L"Close");
    addControl(L"UserExit", L"CancelText", L"Text", 20, 24, 330, 54, 3,
               L"安装已取消，未完成安装。", L"");
    addButton(L"UserExit", L"Close", 300, 149, L"关闭", L"");
    addEvent(L"UserExit", L"Close", L"EndDialog", L"Exit");

    addDialog(L"FatalError", 370, 180, 3, L"安装失败",
              L"Close", L"Close", L"Close");
    addControl(L"FatalError", L"FatalText", L"Text", 20, 24, 330, 54, 3,
               L"安装未能完成。请检查错误信息后重试。", L"");
    addButton(L"FatalError", L"Close", 300, 149, L"关闭", L"");
    addEvent(L"FatalError", L"Close", L"EndDialog", L"Exit");

    addDialog(L"ErrorDlg", 370, 180, 65539, L"安装程序消息",
              L"ErrorOk", L"ErrorOk", L"ErrorOk");
    addControl(L"ErrorDlg", L"ErrorText", L"Text", 20, 24, 330, 90, 3,
               L"[1]", L"");
    addButton(L"ErrorDlg", L"ErrorOk", 300, 149, L"确定", L"");
    addEvent(L"ErrorDlg", L"ErrorOk", L"EndDialog", L"ErrorOk");

    insertRow(database, installer, L"TextStyle",
              {L"TextStyle", L"FaceName", L"Size", L"Color", L"StyleBits"},
              {Cell(L"DlgFont9"), Cell(L"Microsoft YaHei"), Cell(9), Cell(), Cell(0)});
}

void addCabinetRow(IDispatch* database, IDispatch* installer,
                   const fs::path& cabinetPath) {
    const std::wstring sql = L"INSERT INTO `_Streams` (`Name`,`Data`) VALUES (?,?)";
    Variant viewValue = invoke(database, L"OpenView", DISPATCH_METHOD,
                               {Variant::text(sql)});
    ComObject view(asDispatch(viewValue, L"OpenView"));
    Variant recordValue = invoke(installer, L"CreateRecord", DISPATCH_METHOD,
                                 {Variant::integer(2)});
    ComObject record(asDispatch(recordValue, L"CreateRecord"));
    // The leading # belongs to Media.Cabinet, not the _Streams key.
    setRecordString(record.get(), 1, L"cab1.cab");
    invoke(record.get(), L"SetStream", DISPATCH_METHOD,
           {Variant::integer(2), Variant::text(cabinetPath.wstring())});
    invoke(view.get(), L"Execute", DISPATCH_METHOD, {Variant::dispatch(record.get())});
    invoke(view.get(), L"Close", DISPATCH_METHOD);
}

void setSummaryProperty(IDispatch* summary, LONG propertyId, const std::wstring& value) {
    // Indexed COM property setters receive (property value, index) in reverse COM order.
    invoke(summary, L"Property", DISPATCH_PROPERTYPUT,
           {Variant::integer(propertyId), Variant::text(value)}, true);
}

void setSummaryProperty(IDispatch* summary, LONG propertyId, LONG value) {
    invoke(summary, L"Property", DISPATCH_PROPERTYPUT,
           {Variant::integer(propertyId), Variant::integer(value)}, true);
}

std::wstring makeCreateTable(const std::wstring& name, const std::wstring& definitions,
                             const std::wstring& primaryKey) {
    std::wstring quotedKeys;
    size_t start = 0;
    while (start < primaryKey.size()) {
        const size_t comma = primaryKey.find(L',', start);
        size_t end = comma == std::wstring::npos ? primaryKey.size() : comma;
        while (start < end && iswspace(primaryKey[start])) ++start;
        while (end > start && iswspace(primaryKey[end - 1])) --end;
        if (start == end) throw AppError("Invalid MSI table primary key.");
        if (!quotedKeys.empty()) quotedKeys += L",";
        quotedKeys += L"`" + primaryKey.substr(start, end - start) + L"`";
        if (comma == std::wstring::npos) break;
        start = comma + 1;
    }
    return L"CREATE TABLE `" + name + L"` (" + definitions +
           L" PRIMARY KEY " + quotedKeys + L")";
}

void createMsiDatabase(const Input& input, const ScannedInput& scanned,
                       const std::wstring& version, const std::wstring& upgradeCode,
                       const std::wstring& productCode, const std::wstring& packageCode,
                       const std::wstring& installFolderTarget,
                       const fs::path& cabinetPath, const fs::path& databasePath) {
    CLSID installerClsid{};
    checkHr(CLSIDFromProgID(L"WindowsInstaller.Installer", &installerClsid),
            L"CLSIDFromProgID(WindowsInstaller.Installer)");
    IDispatch* rawInstaller = nullptr;
    checkHr(CoCreateInstance(installerClsid, nullptr, CLSCTX_INPROC_SERVER,
                             IID_IDispatch, reinterpret_cast<void**>(&rawInstaller)),
            L"CoCreateInstance(WindowsInstaller.Installer)");
    ComObject installer(rawInstaller);

    Variant databaseValue = invoke(rawInstaller, L"OpenDatabase", DISPATCH_METHOD,
                                   {Variant::text(databasePath.wstring()),
                                    Variant::integer(3)});
    ComObject database(asDispatch(databaseValue, L"OpenDatabase"));
    IDispatch* db = database.get();

    const std::vector<std::wstring> schemas = {
        makeCreateTable(L"Property",
            L"`Property` CHAR(72) NOT NULL, `Value` CHAR(0) NOT NULL LOCALIZABLE", L"Property"),
        makeCreateTable(L"Directory",
            L"`Directory` CHAR(72) NOT NULL, `Directory_Parent` CHAR(72), `DefaultDir` CHAR(255) NOT NULL",
            L"Directory"),
        makeCreateTable(L"Component",
            L"`Component` CHAR(72) NOT NULL, `ComponentId` CHAR(38), `Directory_` CHAR(72) NOT NULL, "
            L"`Attributes` SHORT NOT NULL, `Condition` CHAR(255), `KeyPath` CHAR(72)", L"Component"),
        makeCreateTable(L"Feature",
            L"`Feature` CHAR(38) NOT NULL, `Feature_Parent` CHAR(38), `Title` CHAR(64), "
            L"`Description` CHAR(255), `Display` SHORT, `Level` SHORT NOT NULL, "
            L"`Directory_` CHAR(72) NOT NULL, `Attributes` SHORT NOT NULL", L"Feature"),
        makeCreateTable(L"FeatureComponents",
            L"`Feature_` CHAR(38) NOT NULL, `Component_` CHAR(72) NOT NULL",
            L"Feature_, Component_"),
        makeCreateTable(L"CreateFolder",
            L"`Directory_` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL",
            L"Directory_, Component_"),
        makeCreateTable(L"File",
            L"`File` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL, `FileName` CHAR(255) NOT NULL, "
            L"`FileSize` LONG NOT NULL, `Version` CHAR(72), `Language` CHAR(20), "
            L"`Attributes` SHORT NOT NULL, `Sequence` SHORT NOT NULL", L"File"),
        makeCreateTable(L"Media",
            L"`DiskId` SHORT NOT NULL, `LastSequence` SHORT NOT NULL, `DiskPrompt` CHAR(64), "
            L"`Cabinet` CHAR(255), `VolumeLabel` CHAR(32), `Source` CHAR(72)", L"DiskId"),
        makeCreateTable(L"Upgrade",
            L"`UpgradeCode` CHAR(38) NOT NULL, `VersionMin` CHAR(20), `VersionMax` CHAR(20), "
            L"`Language` CHAR(255), `Attributes` SHORT NOT NULL, `Remove` CHAR(255), "
            L"`ActionProperty` CHAR(72) NOT NULL",
            L"UpgradeCode, VersionMin, VersionMax, Language, Attributes"),
        makeCreateTable(L"InstallExecuteSequence",
            L"`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT",
            L"Action"),
        makeCreateTable(L"InstallUISequence",
            L"`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT",
            L"Action"),
        makeCreateTable(L"CustomAction",
            L"`Action` CHAR(72) NOT NULL, `Type` SHORT NOT NULL, "
            L"`Source` CHAR(72), `Target` CHAR(255)", L"Action"),
        makeCreateTable(L"Dialog",
            L"`Dialog` CHAR(72) NOT NULL, `HCentering` SHORT NOT NULL, "
            L"`VCentering` SHORT NOT NULL, `Width` SHORT NOT NULL, "
            L"`Height` SHORT NOT NULL, `Attributes` LONG, `Title` CHAR(0), "
            L"`Control_First` CHAR(50) NOT NULL, `Control_Default` CHAR(50), "
            L"`Control_Cancel` CHAR(50)", L"Dialog"),
        makeCreateTable(L"Control",
            L"`Dialog_` CHAR(72) NOT NULL, `Control` CHAR(50) NOT NULL, "
            L"`Type` CHAR(20) NOT NULL, `X` SHORT NOT NULL, `Y` SHORT NOT NULL, "
            L"`Width` SHORT NOT NULL, `Height` SHORT NOT NULL, `Attributes` LONG, "
            L"`Property` CHAR(72), `Text` CHAR(0), `Control_Next` CHAR(50), "
            L"`Help` CHAR(0)", L"Dialog_, Control"),
        makeCreateTable(L"ControlEvent",
            L"`Dialog_` CHAR(72) NOT NULL, `Control_` CHAR(50) NOT NULL, "
            L"`Event` CHAR(50) NOT NULL, `Argument` CHAR(255) NOT NULL, "
            L"`Condition` CHAR(255) NOT NULL, `Ordering` SHORT NOT NULL",
            L"Dialog_, Control_, Event, Argument, Condition"),
        makeCreateTable(L"EventMapping",
            L"`Dialog_` CHAR(72) NOT NULL, `Control_` CHAR(50) NOT NULL, "
            L"`Event` CHAR(50) NOT NULL, `Attribute` CHAR(50) NOT NULL",
            L"Dialog_, Control_, Event"),
        makeCreateTable(L"TextStyle",
            L"`TextStyle` CHAR(72) NOT NULL, `FaceName` CHAR(32) NOT NULL, "
            L"`Size` SHORT NOT NULL, `Color` LONG, `StyleBits` SHORT",
            L"TextStyle"),
        makeCreateTable(L"Shortcut",
            L"`Shortcut` CHAR(72) NOT NULL, `Directory_` CHAR(72) NOT NULL, `Name` CHAR(128) NOT NULL, "
            L"`Component_` CHAR(72) NOT NULL, `Target` CHAR(72) NOT NULL, `Arguments` CHAR(255), "
            L"`Description` CHAR(255), `Hotkey` SHORT, `Icon_` CHAR(72), `IconIndex` SHORT, "
            L"`ShowCmd` SHORT, `WkDir` CHAR(72), `DisplayResourceDLL` CHAR(255), "
            L"`DisplayResourceId` LONG, `DescriptionResourceDLL` CHAR(255), "
            L"`DescriptionResourceId` LONG", L"Shortcut"),
        makeCreateTable(L"LaunchCondition",
            L"`Condition` CHAR(255) NOT NULL, `Description` CHAR(255) NOT NULL", L"Condition"),
    };
    for (const auto& schema : schemas) createTable(db, schema);

    const std::vector<std::pair<std::wstring, std::wstring>> properties = {
        {L"ProductCode", productCode}, {L"ProductLanguage", L"2052"},
        {L"ProductName", input.productName}, {L"ProductVersion", version},
        {L"Manufacturer", L"Native MSI Packager"}, {L"UpgradeCode", upgradeCode},
        {L"ALLUSERS", L"2"}, {L"MSIINSTALLPERUSER", L"1"},
        {L"SecureCustomProperties", L"INSTALLFOLDER;OLDPRODUCTS;NEWERPRODUCTFOUND"},
        {L"DefaultUIFont", L"DlgFont9"}, {L"ErrorDialog", L"ErrorDlg"}
    };
    for (const auto& property : properties) {
        insertRow(db, rawInstaller, L"Property", {L"Property", L"Value"},
                  {Cell(property.first), Cell(property.second)});
    }
    addInstallerDialogs(db, rawInstaller, input.lockInstallPath);
    // Resolve the configured root after Windows Installer has resolved standard folders.
    insertRow(db, rawInstaller, L"CustomAction",
              {L"Action", L"Type", L"Source", L"Target"},
              {Cell(L"SetInstallFolder"), Cell(51), Cell(L"INSTALLFOLDER"),
               Cell(installFolderTarget)});

    insertRow(db, rawInstaller, L"Directory", {L"Directory", L"Directory_Parent", L"DefaultDir"},
              {Cell(L"TARGETDIR"), Cell(), Cell(L"SourceDir")});
    insertRow(db, rawInstaller, L"Directory", {L"Directory", L"Directory_Parent", L"DefaultDir"},
              {Cell(L"LocalAppDataFolder"), Cell(L"TARGETDIR"), Cell(L".")});
    insertRow(db, rawInstaller, L"Directory", {L"Directory", L"Directory_Parent", L"DefaultDir"},
              {Cell(L"DesktopFolder"), Cell(L"TARGETDIR"), Cell(L".")});
    insertRow(db, rawInstaller, L"Directory", {L"Directory", L"Directory_Parent", L"DefaultDir"},
              {Cell(L"ProgramMenuFolder"), Cell(L"TARGETDIR"), Cell(L".")});
    insertRow(db, rawInstaller, L"Directory", {L"Directory", L"Directory_Parent", L"DefaultDir"},
              {Cell(L"INSTALLFOLDER"), Cell(L"LocalAppDataFolder"),
               Cell(L"|" + input.productName)});

    for (const auto& directory : scanned.directories) {
        const fs::path relative(directory.first);
        const std::wstring parentPath = relative.parent_path().native();
        const std::wstring parentId = parentPath.empty()
            ? L"INSTALLFOLDER" : scanned.directories.at(parentPath);
        insertRow(db, rawInstaller, L"Directory", {L"Directory", L"Directory_Parent", L"DefaultDir"},
                  {Cell(directory.second), Cell(parentId),
                   Cell(L"|" + relative.filename().wstring())});
    }

    const std::wstring featureTitle = input.productName.substr(0, 64);
    insertRow(db, rawInstaller, L"Feature",
              {L"Feature", L"Feature_Parent", L"Title", L"Description", L"Display",
               L"Level", L"Directory_", L"Attributes"},
              {Cell(L"MainFeature"), Cell(), Cell(featureTitle), Cell(input.productName),
               Cell(1), Cell(1), Cell(L"INSTALLFOLDER"), Cell(0)});

    // Directory-key-path components let Windows Installer remove empty install
    // directories on uninstall, while file components remain independent.
    std::vector<std::pair<std::wstring, std::wstring>> installedDirectories = {
        {L"INSTALLFOLDER", L"INSTALLDIRCOMPONENT"}
    };
    for (const auto& directory : scanned.directories) {
        installedDirectories.emplace_back(directory.second,
            L"DIRCOMPONENT" + std::to_wstring(installedDirectories.size()));
    }
    for (const auto& directory : installedDirectories) {
        insertRow(db, rawInstaller, L"Component",
                  {L"Component", L"ComponentId", L"Directory_", L"Attributes", L"Condition", L"KeyPath"},
                  {Cell(directory.second), Cell(newGuid()), Cell(directory.first),
                   Cell(0), Cell(), Cell()});
        insertRow(db, rawInstaller, L"CreateFolder", {L"Directory_", L"Component_"},
                  {Cell(directory.first), Cell(directory.second)});
        insertRow(db, rawInstaller, L"FeatureComponents", {L"Feature_", L"Component_"},
                  {Cell(L"MainFeature"), Cell(directory.second)});
    }

    for (size_t i = 0; i < scanned.files.size(); ++i) {
        const auto& file = scanned.files[i];
        insertRow(db, rawInstaller, L"Component",
                  {L"Component", L"ComponentId", L"Directory_", L"Attributes", L"Condition", L"KeyPath"},
                  {Cell(file.componentId), Cell(file.componentGuid), Cell(file.directoryId),
                   Cell(0), Cell(), Cell(file.fileId)});

        const std::wstring filename = L"|" + file.relative.filename().wstring();
        insertRow(db, rawInstaller, L"File",
                  {L"File", L"Component_", L"FileName", L"FileSize", L"Version",
                   L"Language", L"Attributes", L"Sequence"},
                  {Cell(file.fileId), Cell(file.componentId), Cell(filename),
                   Cell(static_cast<int32_t>(file.size)), Cell(), Cell(), Cell(0),
                   Cell(static_cast<int32_t>(i + 1))});
        insertRow(db, rawInstaller, L"FeatureComponents", {L"Feature_", L"Component_"},
                  {Cell(L"MainFeature"), Cell(file.componentId)});
    }

    const auto& mainFile = scanned.files[scanned.mainFileIndex];
    insertRow(db, rawInstaller, L"Shortcut",
              {L"Shortcut", L"Directory_", L"Name", L"Component_", L"Target",
               L"Arguments", L"Description", L"Hotkey", L"Icon_", L"IconIndex",
               L"ShowCmd", L"WkDir", L"DisplayResourceDLL", L"DisplayResourceId",
               L"DescriptionResourceDLL", L"DescriptionResourceId"},
              {Cell(L"DesktopShortcut"), Cell(L"DesktopFolder"), Cell(input.productName),
               Cell(mainFile.componentId), Cell(L"[#" + mainFile.fileId + L"]"),
               Cell(), Cell(input.productName),
               Cell(), Cell(), Cell(), Cell(1), Cell(L"INSTALLFOLDER"),
               Cell(), Cell(), Cell(), Cell()});
    insertRow(db, rawInstaller, L"Shortcut",
              {L"Shortcut", L"Directory_", L"Name", L"Component_", L"Target",
               L"Arguments", L"Description", L"Hotkey", L"Icon_", L"IconIndex",
               L"ShowCmd", L"WkDir", L"DisplayResourceDLL", L"DisplayResourceId",
               L"DescriptionResourceDLL", L"DescriptionResourceId"},
              {Cell(L"StartMenuShortcut"), Cell(L"ProgramMenuFolder"), Cell(input.productName),
               Cell(mainFile.componentId), Cell(L"[#" + mainFile.fileId + L"]"),
               Cell(), Cell(input.productName),
               Cell(), Cell(), Cell(), Cell(1), Cell(L"INSTALLFOLDER"),
               Cell(), Cell(), Cell(), Cell()});

    insertRow(db, rawInstaller, L"Media",
              {L"DiskId", L"LastSequence", L"DiskPrompt", L"Cabinet", L"VolumeLabel", L"Source"},
              {Cell(1), Cell(static_cast<int32_t>(scanned.files.size())), Cell(),
               Cell(L"#cab1.cab"), Cell(), Cell()});

    // Older products are removed before the new product's files are installed.
    insertRow(db, rawInstaller, L"Upgrade",
              {L"UpgradeCode", L"VersionMin", L"VersionMax", L"Language",
               L"Attributes", L"Remove", L"ActionProperty"},
              {Cell(upgradeCode), Cell(), Cell(version), Cell(), Cell(0), Cell(L"ALL"),
               Cell(L"OLDPRODUCTS")});
    // Detect newer products, but never remove them; LaunchCondition blocks a downgrade.
    insertRow(db, rawInstaller, L"Upgrade",
              {L"UpgradeCode", L"VersionMin", L"VersionMax", L"Language",
               L"Attributes", L"Remove", L"ActionProperty"},
              {Cell(upgradeCode), Cell(version), Cell(), Cell(), Cell(2), Cell(),
               Cell(L"NEWERPRODUCTFOUND")});
    insertRow(db, rawInstaller, L"LaunchCondition", {L"Condition", L"Description"},
              {Cell(L"NOT NEWERPRODUCTFOUND"),
               Cell(L"A newer version of this application is already installed.")});

    const std::vector<std::pair<std::wstring, int32_t>> executeActions = {
        {L"FindRelatedProducts", 25}, {L"LaunchConditions", 100},
        {L"CostInitialize", 800}, {L"FileCost", 900}, {L"CostFinalize", 1000},
        {L"SetInstallFolder", 1050},
        {L"InstallValidate", 1400}, {L"RemoveExistingProducts", 1450},
        {L"InstallInitialize", 1500}, {L"ProcessComponents", 1600},
        {L"UnpublishFeatures", 1800}, {L"RemoveShortcuts", 3200},
        {L"RemoveFiles", 3500}, {L"RemoveFolders", 3600},
        {L"CreateFolders", 3700}, {L"InstallFiles", 4000},
        {L"CreateShortcuts", 4500}, {L"RegisterUser", 6000},
        {L"RegisterProduct", 6100}, {L"PublishFeatures", 6200},
        {L"PublishProduct", 6300}, {L"InstallFinalize", 6600}
    };
    for (const auto& action : executeActions) {
        std::wstring condition;
        if (action.first == L"FindRelatedProducts") {
            condition = L"NOT Installed";
        } else if (action.first == L"RemoveExistingProducts") {
            condition = L"OLDPRODUCTS";
        } else if (action.first == L"SetInstallFolder") {
            condition = input.lockInstallPath
                ? L"NOT Installed" : L"NOT Installed AND UILevel < 5";
        }
        insertRow(db, rawInstaller, L"InstallExecuteSequence", {L"Action", L"Condition", L"Sequence"},
                  {Cell(action.first), Cell(condition), Cell(action.second)});
    }
    const std::vector<std::pair<std::wstring, int32_t>> uiActions = {
        {L"FindRelatedProducts", 25}, {L"LaunchConditions", 100},
        {L"CostInitialize", 800}, {L"FileCost", 900}, {L"CostFinalize", 1000},
        {L"SetInstallFolder", 1050},
        {L"WelcomeDlg", 1230}, {L"ProgressDlg", 1280},
        {L"ExecuteAction", 1300}
    };
    for (const auto& action : uiActions) {
        const std::wstring condition =
            action.first == L"FindRelatedProducts" ||
            action.first == L"SetInstallFolder" ? L"NOT Installed" : L"";
        insertRow(db, rawInstaller, L"InstallUISequence", {L"Action", L"Condition", L"Sequence"},
                  {Cell(action.first), Cell(condition), Cell(action.second)});
    }
    for (const auto& dialog : std::vector<std::pair<std::wstring, int32_t>>{
             {L"ExitDialog", -1}, {L"UserExit", -2}, {L"FatalError", -3}}) {
        insertRow(db, rawInstaller, L"InstallUISequence",
                  {L"Action", L"Condition", L"Sequence"},
                  {Cell(dialog.first), Cell(), Cell(dialog.second)});
    }

    addCabinetRow(db, rawInstaller, cabinetPath);

    Variant summaryValue = invoke(db, L"SummaryInformation", DISPATCH_PROPERTYGET,
                                  {Variant::integer(20)});
    ComObject summary(asDispatch(summaryValue, L"SummaryInformation"));
    setSummaryProperty(summary.get(), 2, L"Installation Database");
    setSummaryProperty(summary.get(), 3, input.productName);
    setSummaryProperty(summary.get(), 4, L"Native MSI Packager");
    setSummaryProperty(summary.get(), 5, L"Installer");
    setSummaryProperty(summary.get(), 6, L"Per-user application package");
    setSummaryProperty(summary.get(), 7, L"Intel;2052");
    setSummaryProperty(summary.get(), 9, packageCode);
    setSummaryProperty(summary.get(), 14, 200);
    // Word Count 2 marks the package files as cabinet-compressed sources.
    setSummaryProperty(summary.get(), 15, 2);
    invoke(summary.get(), L"Persist", DISPATCH_METHOD);
    invoke(db, L"Commit", DISPATCH_METHOD);
}

class TemporaryFile {
public:
    explicit TemporaryFile(fs::path path) : path_(std::move(path)) {}
    ~TemporaryFile() {
        std::error_code ignored;
        fs::remove(path_, ignored);
    }
    const fs::path& path() const { return path_; }
private:
    fs::path path_;
};

fs::path temporaryPathBeside(const fs::path& output, const std::wstring& suffix) {
    const fs::path parent = output.parent_path().empty() ? fs::current_path() : output.parent_path();
    return parent / (L"." + output.filename().wstring() + L"." + newGuid() + suffix);
}

void buildPackage(const Input& input, const std::function<void(const std::wstring&)>& log) {
    validateProductName(input.productName);
    const std::wstring version = validateVersion(input.version);
    const std::wstring upgradeCode = canonicalGuid(input.upgradeCode);
    const std::wstring installFolderTarget = makeInstallFolderTarget(input);
    if (input.outputMsi.empty()) throw AppError("Choose an output MSI path.");

    log(L"Validating the selected executable and link libraries...");
    ScannedInput scanned = collectSelectedFiles(input);
    log(L"Selected " + std::to_wstring(scanned.files.size()) +
        L" files; assigning independent component identifiers.");

    const std::wstring productCode = newGuid();
    const std::wstring packageCode = newGuid();
    TemporaryFile cabinet(temporaryPathBeside(input.outputMsi, L".cab.tmp"));
    TemporaryFile database(temporaryPathBeside(input.outputMsi, L".msi.tmp.msi"));

    log(L"Writing the embedded cabinet...");
    writeCabinet(scanned.files, cabinet.path());
    log(L"Creating MSI tables through Windows Installer COM...");
    createMsiDatabase(input, scanned, version, upgradeCode, productCode,
                      packageCode, installFolderTarget, cabinet.path(),
                      database.path());

    if (!MoveFileExW(database.path().c_str(), input.outputMsi.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw AppError(narrow(L"Unable to move the completed MSI into place (Windows error " +
                              std::to_wstring(GetLastError()) + L")."));
    }
    log(L"Created " + input.outputMsi.wstring());
    log(L"ProductCode: " + productCode);
    log(L"Keep UpgradeCode unchanged for every release: " + upgradeCode);
}

void setControlFont(HWND control) {
    SendMessageW(control, WM_SETFONT,
                 reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
}

HWND createControl(DWORD exStyle, const wchar_t* className, const wchar_t* text,
                   DWORD style, int id) {
    HWND control = CreateWindowExW(exStyle, className, text, style,
                                   0, 0, 10, 10, g_window,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   GetModuleHandleW(nullptr), nullptr);
    if (control) setControlFont(control);
    return control;
}

void createUi(HWND window) {
    g_window = window;
    createControl(0, L"STATIC", L"软件名称", WS_CHILD | WS_VISIBLE, -1);
    g_productName = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, kProductNameId);
    createControl(0, L"STATIC", L"版本号 (major.minor.build)", WS_CHILD | WS_VISIBLE, -1);
    g_version = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"1.0.0",
                              WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, kVersionId);
    createControl(0, L"STATIC", L"固定 UpgradeCode", WS_CHILD | WS_VISIBLE, -1);
    g_upgradeCode = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, kUpgradeCodeId);

    createControl(0, L"STATIC", L"默认安装根目录", WS_CHILD | WS_VISIBLE, -1);
    g_installBasePath = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"%LOCALAPPDATA%",
                                     WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                     kInstallBasePathId);

    createControl(0, L"STATIC", L"主程序 EXE", WS_CHILD | WS_VISIBLE, -1);
    g_mainExe = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                              WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, kMainExeId);
    createControl(0, L"BUTTON", L"选择 EXE...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                  1102);

    createControl(0, L"STATIC", L"链接库 DLL（可多选）", WS_CHILD | WS_VISIBLE, -1);
    g_libraryList = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_READONLY,
                                  kLibraryListId);
    createControl(0, L"BUTTON", L"选择链接库...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                  1104);

    createControl(0, L"STATIC", L"输出 MSI", WS_CHILD | WS_VISIBLE, -1);
    g_outputMsi = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, kOutputMsiId);
    createControl(0, L"BUTTON", L"保存为...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                  1103);

    g_lockInstallPath = createControl(0, L"BUTTON", L"安装时禁止修改安装路径",
                                     WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX |
                                     WS_TABSTOP, kLockInstallPathId);
    g_buildButton = createControl(0, L"BUTTON", L"开始打包",
                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, kBuildButtonId);
    g_log = createControl(WS_EX_CLIENTEDGE, L"EDIT", L"",
                          WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOVSCROLL |
                          ES_READONLY | WS_VSCROLL | ES_NOHIDESEL, kLogId);
    SendMessageW(g_log, EM_SETLIMITTEXT, 1024 * 1024, 0);

    if (!g_productName || !g_version || !g_upgradeCode || !g_installBasePath ||
        !g_mainExe || !g_libraryList || !g_outputMsi || !g_lockInstallPath ||
        !g_log || !g_buildButton) {
        throw AppError("Unable to create the application controls.");
    }
}

void layoutUi(HWND window) {
    RECT client{};
    GetClientRect(window, &client);
    const int width = client.right - client.left;
    const int rowHeight = 28;
    const int labelX = 16;
    const int fieldX = 190;
    const int buttonWidth = 120;
    const int margin = 16;
    int y = 16;

    auto position = [&](int id, int x, int top, int w, int h) {
        HWND child = GetDlgItem(window, id);
        if (child) SetWindowPos(child, nullptr, x, top, w, h,
                                SWP_NOZORDER | SWP_NOACTIVATE);
    };
    auto label = [&](int ordinal, int top) {
        int seen = 0;
        HWND child = GetWindow(window, GW_CHILD);
        while (child) {
            wchar_t className[16]{};
            GetClassNameW(child, className, static_cast<int>(std::size(className)));
            if (wcscmp(className, L"Static") == 0) {
                if (seen == ordinal) {
                    SetWindowPos(child, nullptr, labelX, top + 5, fieldX - labelX - 10,
                                 rowHeight, SWP_NOZORDER | SWP_NOACTIVATE);
                    return;
                }
                ++seen;
            }
            child = GetWindow(child, GW_HWNDNEXT);
        }
    };
    for (int i = 0; i < 7; ++i) {
        label(i, y);
        const int editWidth = width - fieldX - buttonWidth - margin * 2;
        const int fieldId[] = {kProductNameId, kVersionId, kUpgradeCodeId,
                               kInstallBasePathId, kMainExeId, kLibraryListId,
                               kOutputMsiId};
        position(fieldId[i], fieldX, y, editWidth, rowHeight);
        if (i == 4) position(1102, width - buttonWidth - margin, y, buttonWidth, rowHeight);
        if (i == 5) position(1104, width - buttonWidth - margin, y, buttonWidth, rowHeight);
        if (i == 6) position(1103, width - buttonWidth - margin, y, buttonWidth, rowHeight);
        y += rowHeight + 8;
    }
    position(kLockInstallPathId, fieldX, y, width - fieldX - margin * 2, rowHeight);
    y += rowHeight + 8;
    position(kBuildButtonId, width - buttonWidth - margin, y, buttonWidth, 32);
    y += 42;
    position(kLogId, margin, y, width - margin * 2,
             std::max(80, static_cast<int>(client.bottom) - y - margin));
}

void chooseMainExecutable() {
    wchar_t path[32768]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_window;
    dialog.lpstrFilter = L"应用程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = static_cast<DWORD>(std::size(path));
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"选择主程序 EXE";
    if (GetOpenFileNameW(&dialog)) {
        SetWindowTextW(g_mainExe, path);
    }
}

void chooseLinkLibraries() {
    std::vector<wchar_t> selection(32768, L'\0');
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_window;
    dialog.lpstrFilter = L"动态链接库 (*.dll)\0*.dll\0所有文件 (*.*)\0*.*\0\0";
    dialog.lpstrFile = selection.data();
    dialog.nMaxFile = static_cast<DWORD>(selection.size());
    dialog.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST |
                   OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"选择要随程序打包的 DLL（可多选）";
    if (!GetOpenFileNameW(&dialog)) return;

    const std::wstring first(selection.data());
    const size_t next = first.size() + 1;
    std::vector<fs::path> chosen;
    if (next >= selection.size() || selection[next] == L'\0') {
        chosen.emplace_back(first);
    } else {
        const fs::path directory(first);
        size_t offset = next;
        while (offset < selection.size() && selection[offset] != L'\0') {
            const std::wstring name(selection.data() + offset);
            chosen.push_back(directory / name);
            offset += name.size() + 1;
        }
    }
    g_selectedLibraries = std::move(chosen);
    std::wstring display;
    for (const auto& library : g_selectedLibraries) {
        if (!display.empty()) display += L"; ";
        display += library.filename().wstring();
    }
    SetWindowTextW(g_libraryList, display.c_str());
}

void chooseOutputMsi() {
    wchar_t path[32768]{};
    GetWindowTextW(g_outputMsi, path, static_cast<int>(std::size(path)));
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = g_window;
    dialog.lpstrFilter = L"Windows Installer 包 (*.msi)\0*.msi\0\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = static_cast<DWORD>(std::size(path));
    dialog.lpstrDefExt = L"msi";
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    dialog.lpstrTitle = L"选择 MSI 保存路径";
    if (GetSaveFileNameW(&dialog)) SetWindowTextW(g_outputMsi, path);
}

void startBuild() {
    if (g_buildRunning) return;
    Input input;
    input.productName = readControlText(g_productName);
    input.version = readControlText(g_version);
    input.upgradeCode = readControlText(g_upgradeCode);
    input.installBasePath = readControlText(g_installBasePath);
    input.lockInstallPath =
        SendMessageW(g_lockInstallPath, BM_GETCHECK, 0, 0) == BST_CHECKED;
    input.mainExecutable = readControlText(g_mainExe);
    input.libraries = g_selectedLibraries;
    input.outputMsi = readControlText(g_outputMsi);

    if (input.mainExecutable.empty() || input.outputMsi.empty()) {
        MessageBoxW(g_window, L"请选择主程序 EXE 和 MSI 保存路径。",
                    L"信息不完整", MB_OK | MB_ICONWARNING);
        return;
    }
    if (input.outputMsi.filename().empty()) {
        MessageBoxW(g_window, L"请输入 MSI 文件名。",
                    L"输出路径无效", MB_OK | MB_ICONWARNING);
        return;
    }
    if (_wcsicmp(input.outputMsi.extension().c_str(), L".msi") != 0) {
        input.outputMsi += L".msi";
        SetWindowTextW(g_outputMsi, input.outputMsi.c_str());
    }

    g_buildRunning = true;
    EnableWindow(g_buildButton, FALSE);
    SetWindowTextW(g_buildButton, L"正在打包...");
    appendLog(L"----------------------------------------");
    g_buildThread = std::thread([input]() {
        bool succeeded = false;
        try {
            ComApartment apartment;
            buildPackage(input, appendLog);
            succeeded = true;
        } catch (const std::exception& error) {
            appendLog(L"错误: " + widen(error.what()));
        }
        PostMessageW(g_window, kBuildFinishedMessage, succeeded ? 1 : 0, 0);
    });
}

LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        try {
            createUi(window);
            layoutUi(window);
            return 0;
        } catch (const std::exception& error) {
            MessageBoxW(window, widen(error.what()).c_str(), L"初始化失败", MB_OK | MB_ICONERROR);
            return -1;
        }
    case WM_SIZE:
        layoutUi(window);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 1102: chooseMainExecutable(); return 0;
        case 1103: chooseOutputMsi(); return 0;
        case 1104: chooseLinkLibraries(); return 0;
        case kBuildButtonId: startBuild(); return 0;
        }
        break;
    case kLogMessage: {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        const int length = GetWindowTextLengthW(g_log);
        SendMessageW(g_log, EM_SETSEL, length, length);
        SendMessageW(g_log, EM_REPLACESEL, FALSE,
                     reinterpret_cast<LPARAM>(text->c_str()));
        return 0;
    }
    case kBuildFinishedMessage:
        if (g_buildThread.joinable()) g_buildThread.join();
        g_buildRunning = false;
        EnableWindow(g_buildButton, TRUE);
        SetWindowTextW(g_buildButton, L"开始打包");
        if (wParam) MessageBoxW(window, L"MSI 已成功生成。", L"完成", MB_OK | MB_ICONINFORMATION);
        return 0;
    case WM_CLOSE:
        if (g_buildRunning) {
            MessageBoxW(window, L"打包仍在进行，请完成后再关闭窗口。",
                        L"正在打包", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(comResult)) {
        MessageBoxW(nullptr, L"无法初始化 COM。", L"启动失败", MB_OK | MB_ICONERROR);
        return 1;
    }

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = windowProcedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass)) {
        MessageBoxW(nullptr, L"无法注册窗口类。", L"启动失败", MB_OK | MB_ICONERROR);
        CoUninitialize();
        return 1;
    }

    HWND window = CreateWindowExW(0, kWindowClass, L"原生 MSI 打包工具",
                                  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                  820, 560, nullptr, nullptr, instance, nullptr);
    if (!window) {
        MessageBoxW(nullptr, L"无法创建主窗口。", L"启动失败", MB_OK | MB_ICONERROR);
        CoUninitialize();
        return 1;
    }
    ShowWindow(window, showCommand);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    CoUninitialize();
    return static_cast<int>(message.wParam);
}
