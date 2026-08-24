#include "base/Base.h"
#include "base/File.h"
#include "base/Win.h"
#include "base/client/FileSource.h"

namespace LocalSend {

namespace {

TempStr ExtLower(Str fileName) {
    TempStr ext = str::DupTemp(path::GetExtTemp(fileName));
    return str::ToLowerInPlace(ext);
}

TempStr ToISO8601(FILETIME ft) {
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st)) {
        return Str{};
    }

    // char* buf = str::Format("%Y-%m-%dT%H:%M:%SZ", );
    TempStr buf = fmt("%04d-%02d-%02dT%02d:%02d:%02dZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

} // namespace

const char* GuessMimeType(Str fileName) {
    char* ext = ExtLower(fileName).s + 1;
    constexpr struct {
        const char* ext;
        const char* mime;
    } table[] = {
        {"png", "image/png"},
        {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"},
        {"gif", "image/gif"},
        {"webp", "image/webp"},
        {"bmp", "image/bmp"},
        {"svg", "image/svg+xml"},
        {"pdf", "application/pdf"},
        {"txt", "text/plain"},
        {"md", "text/markdown"},
        {"csv", "text/csv"},
        {"html", "text/html"},
        {"htm", "text/html"},
        {"json", "application/json"},
        {"xml", "application/xml"},
        {"zip", "application/zip"},
        {"gz", "application/gzip"},
        {"tar", "application/x-tar"},
        {"7z", "application/x-7z-compressed"},
        {"mp3", "audio/mpeg"},
        {"wav", "audio/wav"},
        {"flac", "audio/flac"},
        {"ogg", "audio/ogg"},
        {"m4a", "audio/mp4"},
        {"mp4", "video/mp4"},
        {"mkv", "video/x-matroska"},
        {"webm", "video/webm"},
        {"mov", "video/quicktime"},
        {"avi", "video/x-msvideo"},
    };
    for (const auto& e : table) {
        // printf("ext: %s - %s - %s\n", ext, e.ext, str::EqIS(ext, e.ext) ? "true" : "false");
        if (str::EqIS(Str(ext), Str(e.ext))) return e.mime;
    }
    return "application/octet-stream";
}

bool BuildFileMetadata(Str localPath, Str destPath, Str id, FileMetadata* out) {
    // struct stat st;
    // if (stat(localPath, &st) != 0)
    // 	return false;
    // if (!S_ISREG(st.st_mode))
    // return false;
    if (!file::Exists(localPath)) {
        printf("Error: %s not exists!\n", localPath.s);
        return false;
    }

    // out->id = const_cast<char*>(id);
    out->id = id;
    // out->fileName = str::Dup(path::GetBaseNameTemp(localPath));
    out->fileName = str::Dup(destPath);
    out->size = static_cast<long long>(file::GetSize(localPath));
    Str ft = out->fileName;
    out->fileType = str::Dup(Str(GuessMimeType(ft)));
    out->modified = str::Dup(ToISO8601(file::GetModificationTime(localPath)));
    // upstream removed file::GetAccessTime(); read it directly from Win32.
    FILETIME accessFt{};
    TempWStr localPathW = ToWStrTemp(localPath);
    HANDLE h = CreateFileW(localPathW.s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        GetFileTime(h, nullptr, &accessFt, nullptr);
        CloseHandle(h);
    }
    out->accessed = str::Dup(ToISO8601(accessFt));
    out->localPath = str::Dup(localPath);
    return true;
}

} // namespace LocalSend
