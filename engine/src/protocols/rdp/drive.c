#include "rdp.h"

#include <freerdp/channels/rdpdr.h>
#include <winpr/collections.h>
#include <winpr/file.h>
#include <winpr/nt.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/thread.h>

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FILES 256
#define MAX_PATH_BYTES 4096
#define READDIR_BATCH 100
#define MAX_DIR_ENTRIES 4096
#define MAX_IO (4u * 1024 * 1024)

#define INFO_SUPERSEDED 0
#define INFO_OPENED 1
#define INFO_CREATED 2
#define INFO_OVERWRITTEN 3

#define BLOCK_SIZE 4096u
#define TOTAL_BLOCKS 0x1000000u

typedef struct {
    bool used;
    uint32_t handle;
    char* path;
    nx_drive_entry info;
    bool delete_pending;
    nx_drive_entry* entries;
    int entry_count, entry_index;
    char* pattern;
} drive_file;

typedef struct {
    DEVICE device;
    rdp_t* rdp;
    char* label;
    HANDLE thread;
    wMessageQueue* queue;
    drive_file files[MAX_FILES];
} drive_device;

static NTSTATUS to_ntstatus(const int status) {
    switch (status) {
        case NX_DRIVE_OK:      return STATUS_SUCCESS;
        case NX_DRIVE_ENOENT:  return STATUS_NO_SUCH_FILE;
        case NX_DRIVE_EACCES:  return STATUS_ACCESS_DENIED;
        case NX_DRIVE_EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case NX_DRIVE_EISDIR:  return STATUS_FILE_IS_A_DIRECTORY;
        case NX_DRIVE_ENOTDIR: return STATUS_NOT_A_DIRECTORY;
        case NX_DRIVE_ENOSPC:  return STATUS_DISK_FULL;
        case NX_DRIVE_EINVAL:  return STATUS_INVALID_PARAMETER;
        case NX_DRIVE_ENOSYS:  return STATUS_NOT_IMPLEMENTED;
        default:               return STATUS_UNSUCCESSFUL;
    }
}

static UINT64 filetime(const uint64_t ms) {
    return ms ? (ms + 11644473600000ull) * 10000ull : 0;
}

static bool is_directory(const drive_file* file) {
    return (file->info.attributes & NX_DRIVE_ATTR_DIRECTORY) != 0;
}

static UINT32 attributes_of(const nx_drive_entry* entry) {
    return entry->attributes ? entry->attributes : FILE_ATTRIBUTE_NORMAL;
}

static drive_file* file_by_id(drive_device* drive, const UINT32 id) {
    return id >= 1 && id <= MAX_FILES && drive->files[id - 1].used ? &drive->files[id - 1] : NULL;
}

static void free_listing(drive_file* file) {
    for (int i = 0; i < file->entry_count; i++) free(file->entries[i].name);
    free(file->entries);
    free(file->pattern);
    file->entries = NULL;
    file->pattern = NULL;
    file->entry_count = file->entry_index = 0;
}

static void release_file(drive_file* file) {
    free_listing(file);
    free(file->path);
    memset(file, 0, sizeof(*file));
}

static char* read_path(wStream* s, const UINT32 bytes) {
    if (!Stream_CheckAndLogRequiredLength("rdpdr", s, bytes) || bytes > MAX_PATH_BYTES) return NULL;
    const WCHAR* wide = Stream_ConstPointer(s);
    const size_t chars = _wcsnlen(wide, bytes / sizeof(WCHAR));
    char* raw = chars ? ConvertWCharNToUtf8Alloc(wide, chars, NULL) : strdup("");
    Stream_Seek(s, bytes);
    if (!raw) return NULL;

    const size_t length = strlen(raw);
    char* path = malloc(length + 2);
    if (!path) {
        free(raw);
        return NULL;
    }
    size_t n = 0;
    path[n++] = '\\';
    for (char* part = raw; *part;) {
        char* end = part + strcspn(part, "\\/");
        const size_t part_length = (size_t) (end - part);
        if (part_length == 2 && part[0] == '.' && part[1] == '.') {
            while (n > 1 && path[n - 1] != '\\') n--;
            if (n > 1) n--;
        } else if (part_length && !(part_length == 1 && part[0] == '.')) {
            if (n > 1) path[n++] = '\\';
            memcpy(path + n, part, part_length);
            n += part_length;
        }
        part = *end ? end + 1 : end;
    }
    path[n] = '\0';
    free(raw);
    return path;
}

static bool matches(const char* pattern, const char* name) {
    const char* star = NULL;
    const char* retry = NULL;
    while (*name) {
        if (*pattern == '*') {
            star = pattern++;
            retry = name;
        } else if (*pattern && (*pattern == '?' || tolower((unsigned char) *pattern) == tolower((unsigned char) *name))) {
            pattern++;
            name++;
        } else if (star) {
            pattern = star + 1;
            name = ++retry;
        } else {
            return false;
        }
    }
    while (*pattern == '*') pattern++;
    return !*pattern;
}

static int call(const drive_device* drive, const nx_drive_request* request, nx_drive_reply* reply) {
    return nx_drive_call(drive->rdp->src, request, reply);
}

static WCHAR* wide_name(const char* name, UINT32* bytes) {
    size_t chars = 0;
    WCHAR* wide = ConvertUtf8ToWCharAlloc(name, &chars);
    *bytes = wide ? (UINT32) (chars * sizeof(WCHAR)) : 0;
    return wide;
}

static const char* disposition_name(const UINT32 disposition) {
    switch (disposition) {
        case FILE_CREATE:       return "create";
        case FILE_OPEN:         return "open";
        case FILE_OPEN_IF:      return "open-or-create";
        case FILE_OVERWRITE:    return "overwrite";
        case FILE_OVERWRITE_IF: return "overwrite-or-create";
        case FILE_SUPERSEDE:    return "supersede";
        default:                return "open";
    }
}

static UINT32 access_flags(const UINT32 access) {
    UINT32 flags = 0;
    if (access & GENERIC_ALL) flags |= 0x03;
    if (access & (GENERIC_READ | FILE_READ_DATA)) flags |= 0x01;
    if (access & (GENERIC_WRITE | FILE_WRITE_DATA)) flags |= 0x02;
    if (access & FILE_APPEND_DATA) flags |= 0x04;
    return flags ? flags : 0x01;
}

static void irp_create(drive_device* drive, IRP* irp) {
    wStream* in = irp->input;
    UINT32 file_id = 0;
    UINT8 information = 0;

    if (!Stream_CheckAndLogRequiredLength("rdpdr", in, 32)) {
        irp->IoStatus = STATUS_INVALID_PARAMETER;
        goto done;
    }
    UINT32 access, disposition, options, path_bytes;
    Stream_Read_UINT32(in, access);
    Stream_Seek(in, 16);
    Stream_Read_UINT32(in, disposition);
    Stream_Read_UINT32(in, options);
    Stream_Read_UINT32(in, path_bytes);

    char* path = read_path(in, path_bytes);
    int slot = -1;
    for (int i = 0; i < MAX_FILES && slot < 0; i++)
        if (!drive->files[i].used) slot = i;
    if (!path || slot < 0) {
        free(path);
        irp->IoStatus = path ? STATUS_TOO_MANY_OPENED_FILES : STATUS_INVALID_PARAMETER;
        goto done;
    }

    nx_drive_request request = {
        .op = NX_DRIVE_OPEN, .path = path, .flags = access_flags(access),
        .disposition = disposition_name(disposition), .directory = (options & FILE_DIRECTORY_FILE) != 0,
    };
    nx_drive_reply reply;
    int status = call(drive, &request, &reply);

    if (status == NX_DRIVE_OK && (options & FILE_NON_DIRECTORY_FILE) && (reply.entry.attributes & NX_DRIVE_ATTR_DIRECTORY)) {
        nx_drive_reply closed;
        call(drive, &(nx_drive_request) { .op = NX_DRIVE_CLOSE, .handle = reply.handle }, &closed);
        nx_drive_reply_free(&closed);
        status = NX_DRIVE_EISDIR;
    }

    if (status == NX_DRIVE_OK) {
        drive_file* file = &drive->files[slot];
        file->used = true;
        file->handle = reply.handle;
        file->path = path;
        file->info = reply.entry;
        file->delete_pending = (options & FILE_DELETE_ON_CLOSE) != 0;
        file_id = (UINT32) slot + 1;
        information = disposition == FILE_SUPERSEDE ? INFO_SUPERSEDED
            : disposition == FILE_CREATE ? INFO_CREATED
            : disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF ? INFO_OVERWRITTEN : INFO_OPENED;
    } else {
        free(path);
        irp->IoStatus = to_ntstatus(status);
    }
    nx_drive_reply_free(&reply);

done:
    Stream_Write_UINT32(irp->output, file_id);
    Stream_Write_UINT8(irp->output, information);
}

static void irp_close(drive_device* drive, IRP* irp) {
    drive_file* file = file_by_id(drive, irp->FileId);
    if (file) {
        nx_drive_reply reply;
        nx_drive_request request = { .op = file->delete_pending ? NX_DRIVE_UNLINK : NX_DRIVE_CLOSE, .handle = file->handle,
                                     .directory = is_directory(file) };
        call(drive, &request, &reply);
        nx_drive_reply_free(&reply);
        release_file(file);
    } else {
        irp->IoStatus = STATUS_UNSUCCESSFUL;
    }
    Stream_Zero(irp->output, 5);
}

static void irp_read(drive_device* drive, IRP* irp) {
    drive_file* file = file_by_id(drive, irp->FileId);
    UINT32 length = 0, done = 0;
    UINT64 offset = 0;

    if (!file || !Stream_CheckAndLogRequiredLength("rdpdr", irp->input, 12)) {
        irp->IoStatus = STATUS_UNSUCCESSFUL;
    } else {
        Stream_Read_UINT32(irp->input, length);
        Stream_Read_UINT64(irp->input, offset);
        if (length > MAX_IO) length = MAX_IO;
    }

    if (irp->IoStatus == STATUS_SUCCESS && !Stream_EnsureRemainingCapacity(irp->output, 4 + (size_t) length)) {
        irp->IoStatus = STATUS_NO_MEMORY;
        length = 0;
    }
    const size_t length_at = Stream_GetPosition(irp->output);
    Stream_Write_UINT32(irp->output, 0);

    while (irp->IoStatus == STATUS_SUCCESS && done < length) {
        const UINT32 chunk = length - done > NX_DRIVE_CHUNK ? NX_DRIVE_CHUNK : length - done;
        nx_drive_reply reply;
        const int status = call(drive, &(nx_drive_request) { .op = NX_DRIVE_READ, .handle = file->handle, .offset = offset + done, .length = chunk }, &reply);
        const size_t got = reply.data_length > chunk ? chunk : reply.data_length;
        if (status == NX_DRIVE_OK) Stream_Write(irp->output, reply.data, got);
        nx_drive_reply_free(&reply);
        if (status != NX_DRIVE_OK) {
            if (!done) irp->IoStatus = to_ntstatus(status);
            break;
        }
        done += (UINT32) got;
        if (got < chunk) break;
    }
    if (irp->IoStatus == STATUS_SUCCESS && length && !done) irp->IoStatus = STATUS_END_OF_FILE;

    const size_t end = Stream_GetPosition(irp->output);
    Stream_SetPosition(irp->output, length_at);
    Stream_Write_UINT32(irp->output, done);
    Stream_SetPosition(irp->output, end);
}

static void irp_write(drive_device* drive, IRP* irp) {
    drive_file* file = file_by_id(drive, irp->FileId);
    UINT32 length = 0, done = 0;
    UINT64 offset = 0;

    if (!file || !Stream_CheckAndLogRequiredLength("rdpdr", irp->input, 32)) {
        irp->IoStatus = STATUS_UNSUCCESSFUL;
    } else {
        Stream_Read_UINT32(irp->input, length);
        Stream_Read_UINT64(irp->input, offset);
        Stream_Seek(irp->input, 20);
        if (!Stream_CheckAndLogRequiredLength("rdpdr", irp->input, length)) irp->IoStatus = STATUS_INVALID_PARAMETER;
    }

    const BYTE* data = Stream_ConstPointer(irp->input);
    while (irp->IoStatus == STATUS_SUCCESS && done < length) {
        const UINT32 chunk = length - done > NX_DRIVE_CHUNK ? NX_DRIVE_CHUNK : length - done;
        nx_drive_reply reply;
        int status = call(drive, &(nx_drive_request) { .op = NX_DRIVE_WRITE, .handle = file->handle, .offset = offset + done,
                                                        .data = data + done, .data_length = chunk }, &reply);
        const UINT32 written = reply.written > chunk ? chunk : reply.written;
        nx_drive_reply_free(&reply);
        if (status != NX_DRIVE_OK) {
            irp->IoStatus = to_ntstatus(status);
            break;
        }
        done += written;
        if (written < chunk) break;
    }
    if (file && offset + done > file->info.size) file->info.size = offset + done;

    Stream_Write_UINT32(irp->output, done);
    Stream_Write_UINT8(irp->output, 0);
}

static void irp_query_information(drive_device* drive, IRP* irp) {
    drive_file* file = file_by_id(drive, irp->FileId);
    UINT32 info_class = 0;
    if (file && Stream_CheckAndLogRequiredLength("rdpdr", irp->input, 4)) Stream_Read_UINT32(irp->input, info_class);

    if (!file) {
        irp->IoStatus = STATUS_UNSUCCESSFUL;
        Stream_Write_UINT32(irp->output, 0);
        return;
    }

    nx_drive_reply reply;
    if (call(drive, &(nx_drive_request) { .op = NX_DRIVE_STAT, .path = file->path }, &reply) == NX_DRIVE_OK) {
        if (reply.entry.size > file->info.size || !is_directory(file)) file->info.size = reply.entry.size;
        if (reply.entry.mtime) file->info.mtime = reply.entry.mtime;
    }
    nx_drive_reply_free(&reply);

    const nx_drive_entry* info = &file->info;
    switch (info_class) {
        case FileBasicInformation:
            Stream_Write_UINT32(irp->output, 36);
            Stream_Write_UINT64(irp->output, filetime(info->ctime));
            Stream_Write_UINT64(irp->output, filetime(info->atime));
            Stream_Write_UINT64(irp->output, filetime(info->mtime));
            Stream_Write_UINT64(irp->output, filetime(info->mtime));
            Stream_Write_UINT32(irp->output, attributes_of(info));
            break;

        case FileStandardInformation:
            Stream_Write_UINT32(irp->output, 22);
            Stream_Write_UINT64(irp->output, info->size);
            Stream_Write_UINT64(irp->output, info->size);
            Stream_Write_UINT32(irp->output, 1);
            Stream_Write_UINT8(irp->output, file->delete_pending);
            Stream_Write_UINT8(irp->output, is_directory(file));
            break;

        case FileAttributeTagInformation:
            Stream_Write_UINT32(irp->output, 8);
            Stream_Write_UINT32(irp->output, attributes_of(info));
            Stream_Write_UINT32(irp->output, 0);
            break;

        default:
            irp->IoStatus = STATUS_UNSUCCESSFUL;
            Stream_Write_UINT32(irp->output, 0);
    }
}

static void irp_set_information(drive_device* drive, IRP* irp) {
    drive_file* file = file_by_id(drive, irp->FileId);
    UINT32 info_class = 0, length = 0;
    wStream* in = irp->input;

    if (!file || !Stream_CheckAndLogRequiredLength("rdpdr", in, 32)) {
        irp->IoStatus = STATUS_UNSUCCESSFUL;
        Stream_Write_UINT32(irp->output, 0);
        return;
    }
    Stream_Read_UINT32(in, info_class);
    Stream_Read_UINT32(in, length);
    Stream_Seek(in, 24);

    nx_drive_reply reply = { 0 };
    int status = NX_DRIVE_OK;
    switch (info_class) {
        case FileEndOfFileInformation:
            if (Stream_GetRemainingLength(in) >= 8) {
                UINT64 size;
                Stream_Read_UINT64(in, size);
                status = call(drive, &(nx_drive_request) { .op = NX_DRIVE_TRUNCATE, .handle = file->handle, .offset = size }, &reply);
                if (status == NX_DRIVE_OK) file->info.size = size;
            }
            break;

        case FileDispositionInformation: {
            UINT8 remove = 1;
            if (length && Stream_GetRemainingLength(in) >= 1) Stream_Read_UINT8(in, remove);
            file->delete_pending = remove != 0;
            break;
        }

        case FileRenameInformation:
            if (Stream_GetRemainingLength(in) >= 6) {
                UINT32 name_bytes;
                Stream_Seek(in, 2);
                Stream_Read_UINT32(in, name_bytes);
                char* path = read_path(in, name_bytes);
                if (!path) status = NX_DRIVE_EINVAL;
                else {
                    status = call(drive, &(nx_drive_request) { .op = NX_DRIVE_RENAME, .handle = file->handle, .path = path }, &reply);
                    if (status == NX_DRIVE_OK) {
                        free(file->path);
                        file->path = path;
                    } else {
                        free(path);
                    }
                }
            }
            break;

        case FileBasicInformation:
        case FileAllocationInformation:
            break;

        default:
            status = NX_DRIVE_ENOSYS;
    }
    nx_drive_reply_free(&reply);

    irp->IoStatus = to_ntstatus(status);
    Stream_Write_UINT32(irp->output, length);
}

static void irp_query_volume_information(const drive_device* drive, IRP* irp) {
    UINT32 info_class = 0;
    if (Stream_CheckAndLogRequiredLength("rdpdr", irp->input, 4)) Stream_Read_UINT32(irp->input, info_class);

    size_t label_chars = 0, name_chars = 0;
    WCHAR* label = ConvertUtf8ToWCharAlloc(drive->label, &label_chars);
    WCHAR* name = ConvertUtf8ToWCharAlloc("NTFS", &name_chars);
    const UINT32 label_bytes = label ? (UINT32) ((label_chars + 1) * sizeof(WCHAR)) : 0;
    const UINT32 name_bytes = name ? (UINT32) (name_chars * sizeof(WCHAR)) : 0;

    if (!Stream_EnsureRemainingCapacity(irp->output, 64 + label_bytes + name_bytes)) {
        irp->IoStatus = STATUS_NO_MEMORY;
        info_class = 0;
    }

    switch (info_class) {
        case FileFsVolumeInformation:
            Stream_Write_UINT32(irp->output, 17 + label_bytes);
            Stream_Write_UINT64(irp->output, 0);
            Stream_Write_UINT32(irp->output, 0x4E455854);
            Stream_Write_UINT32(irp->output, label_bytes);
            Stream_Write_UINT8(irp->output, 0);
            if (label) Stream_Write(irp->output, label, label_bytes);
            break;

        case FileFsSizeInformation:
            Stream_Write_UINT32(irp->output, 24);
            Stream_Write_UINT64(irp->output, TOTAL_BLOCKS);
            Stream_Write_UINT64(irp->output, TOTAL_BLOCKS);
            Stream_Write_UINT32(irp->output, 1);
            Stream_Write_UINT32(irp->output, BLOCK_SIZE);
            break;

        case FileFsFullSizeInformation:
            Stream_Write_UINT32(irp->output, 32);
            Stream_Write_UINT64(irp->output, TOTAL_BLOCKS);
            Stream_Write_UINT64(irp->output, TOTAL_BLOCKS);
            Stream_Write_UINT64(irp->output, TOTAL_BLOCKS);
            Stream_Write_UINT32(irp->output, 1);
            Stream_Write_UINT32(irp->output, BLOCK_SIZE);
            break;

        case FileFsAttributeInformation:
            Stream_Write_UINT32(irp->output, 12 + name_bytes);
            Stream_Write_UINT32(irp->output, FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK);
            Stream_Write_UINT32(irp->output, 255);
            Stream_Write_UINT32(irp->output, name_bytes);
            if (name) Stream_Write(irp->output, name, name_bytes);
            break;

        case FileFsDeviceInformation:
            Stream_Write_UINT32(irp->output, 8);
            Stream_Write_UINT32(irp->output, FILE_DEVICE_DISK);
            Stream_Write_UINT32(irp->output, 0);
            break;

        default:
            if (irp->IoStatus == STATUS_SUCCESS) irp->IoStatus = STATUS_UNSUCCESSFUL;
            Stream_Write_UINT32(irp->output, 0);
    }
    free(label);
    free(name);
}

static int load_listing(drive_device* drive, drive_file* file, const char* query_path) {
    free_listing(file);
    const char* last = strrchr(query_path, '\\');
    file->pattern = strdup(last ? last + 1 : query_path);
    if (!file->pattern) return NX_DRIVE_EIO;

    for (uint64_t offset = 0; file->entry_count < MAX_DIR_ENTRIES;) {
        nx_drive_reply reply;
        const int status = call(drive, &(nx_drive_request) { .op = NX_DRIVE_READDIR, .handle = file->handle, .offset = offset, .length = READDIR_BATCH }, &reply);
        const int received = reply.entry_count;
        if (status != NX_DRIVE_OK) {
            nx_drive_reply_free(&reply);
            return status;
        }

        nx_drive_entry* grown = realloc(file->entries, sizeof(nx_drive_entry) * (size_t) (file->entry_count + received + 1));
        if (!grown) {
            nx_drive_reply_free(&reply);
            return NX_DRIVE_EIO;
        }
        file->entries = grown;
        for (int i = 0; i < received; i++) {
            nx_drive_entry* entry = &reply.entries[i];
            if (!entry->name || !matches(file->pattern, entry->name)) continue;
            file->entries[file->entry_count++] = *entry;
            entry->name = NULL;
        }
        nx_drive_reply_free(&reply);

        offset += (uint64_t) received;
        if (received < READDIR_BATCH) break;
    }
    return NX_DRIVE_OK;
}

static void irp_query_directory(drive_device* drive, IRP* irp) {
    drive_file* file = file_by_id(drive, irp->FileId);
    wStream* in = irp->input;
    UINT32 info_class = 0, path_bytes = 0;
    UINT8 initial = 0;

    if (!file || !Stream_CheckAndLogRequiredLength("rdpdr", in, 32)) {
        irp->IoStatus = STATUS_UNSUCCESSFUL;
        Stream_Write_UINT32(irp->output, 0);
        return;
    }
    Stream_Read_UINT32(in, info_class);
    Stream_Read_UINT8(in, initial);
    Stream_Read_UINT32(in, path_bytes);
    Stream_Seek(in, 23);

    if (initial) {
        char* path = read_path(in, path_bytes);
        const int status = path ? load_listing(drive, file, path) : NX_DRIVE_EINVAL;
        free(path);
        if (status != NX_DRIVE_OK) {
            irp->IoStatus = to_ntstatus(status);
            Stream_Write_UINT32(irp->output, 0);
            return;
        }
    }

    if (file->entry_index >= file->entry_count) {
        irp->IoStatus = initial ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
        Stream_Write_UINT32(irp->output, 0);
        Stream_Write_UINT8(irp->output, 0);
        return;
    }

    const nx_drive_entry* entry = &file->entries[file->entry_index++];
    UINT32 name_bytes = 0;
    WCHAR* name = wide_name(entry->name, &name_bytes);
    if (!Stream_EnsureRemainingCapacity(irp->output, 128 + name_bytes)) {
        free(name);
        irp->IoStatus = STATUS_NO_MEMORY;
        Stream_Write_UINT32(irp->output, 0);
        return;
    }

    wStream* out = irp->output;
    switch (info_class) {
        case FileDirectoryInformation:
        case FileFullDirectoryInformation:
        case FileBothDirectoryInformation: {
            const UINT32 fixed = info_class == FileDirectoryInformation ? 64 : info_class == FileFullDirectoryInformation ? 68 : 93;
            Stream_Write_UINT32(out, fixed + name_bytes);
            Stream_Write_UINT32(out, 0);
            Stream_Write_UINT32(out, 0);
            Stream_Write_UINT64(out, filetime(entry->ctime));
            Stream_Write_UINT64(out, filetime(entry->atime));
            Stream_Write_UINT64(out, filetime(entry->mtime));
            Stream_Write_UINT64(out, filetime(entry->mtime));
            Stream_Write_UINT64(out, entry->size);
            Stream_Write_UINT64(out, entry->size);
            Stream_Write_UINT32(out, attributes_of(entry));
            Stream_Write_UINT32(out, name_bytes);
            if (info_class != FileDirectoryInformation) Stream_Write_UINT32(out, 0);
            if (info_class == FileBothDirectoryInformation) {
                Stream_Write_UINT8(out, 0);
                Stream_Zero(out, 24);
            }
            if (name) Stream_Write(out, name, name_bytes);
            break;
        }

        case FileNamesInformation:
            Stream_Write_UINT32(out, 12 + name_bytes);
            Stream_Write_UINT32(out, 0);
            Stream_Write_UINT32(out, 0);
            Stream_Write_UINT32(out, name_bytes);
            if (name) Stream_Write(out, name, name_bytes);
            break;

        default:
            irp->IoStatus = STATUS_NO_MORE_FILES;
            Stream_Write_UINT32(out, 0);
            Stream_Write_UINT8(out, 0);
    }
    free(name);
}

static void handle_irp(drive_device* drive, IRP* irp) {
    irp->IoStatus = STATUS_SUCCESS;

    switch (irp->MajorFunction) {
        case IRP_MJ_CREATE:                   irp_create(drive, irp); break;
        case IRP_MJ_CLOSE:                    irp_close(drive, irp); break;
        case IRP_MJ_READ:                     irp_read(drive, irp); break;
        case IRP_MJ_WRITE:                    irp_write(drive, irp); break;
        case IRP_MJ_QUERY_INFORMATION:        irp_query_information(drive, irp); break;
        case IRP_MJ_SET_INFORMATION:          irp_set_information(drive, irp); break;
        case IRP_MJ_QUERY_VOLUME_INFORMATION: irp_query_volume_information(drive, irp); break;

        case IRP_MJ_DIRECTORY_CONTROL:
            if (irp->MinorFunction == IRP_MN_QUERY_DIRECTORY) irp_query_directory(drive, irp);
            else {
                irp->Discard(irp);
                return;
            }
            break;

        case IRP_MJ_DEVICE_CONTROL:
            Stream_Write_UINT32(irp->output, 0);
            break;

        case IRP_MJ_LOCK_CONTROL:
            Stream_Zero(irp->output, 5);
            break;

        default:
            irp->IoStatus = STATUS_NOT_SUPPORTED;
    }
    irp->Complete(irp);
}

static DWORD WINAPI drive_thread(const LPVOID arg) {
    drive_device* drive = arg;
    wMessage message;
    while (MessageQueue_Wait(drive->queue) && MessageQueue_Peek(drive->queue, &message, TRUE)) {
        if (message.id == WMQ_QUIT) break;
        if (message.wParam) handle_irp(drive, message.wParam);
    }
    return 0;
}

static UINT drive_irp_request(DEVICE* device, IRP* irp) {
    drive_device* drive = (drive_device*) device;
    if (!MessageQueue_Post(drive->queue, NULL, 0, irp, NULL)) {
        irp->Discard(irp);
        return ERROR_INTERNAL_ERROR;
    }
    return CHANNEL_RC_OK;
}

static UINT drive_free(DEVICE* device) {
    drive_device* drive = (drive_device*) device;
    if (drive->thread) {
        MessageQueue_PostQuit(drive->queue, 0);
        WaitForSingleObject(drive->thread, INFINITE);
        CloseHandle(drive->thread);
    }
    for (int i = 0; i < MAX_FILES; i++)
        if (drive->files[i].used) release_file(&drive->files[i]);
    MessageQueue_Free(drive->queue);
    Stream_Free(drive->device.data, TRUE);
    free(drive->label);
    free(drive);
    return CHANNEL_RC_OK;
}

static void discard_irp(void* object) {
    wMessage* message = object;
    IRP* irp = message && message->id != WMQ_QUIT ? message->wParam : NULL;
    if (irp) irp->Discard(irp);
}

UINT VCAPITYPE rdp_drive_entry(const PDEVICE_SERVICE_ENTRY_POINTS entry_points) {
    const RDPDR_DRIVE* settings = (const RDPDR_DRIVE*) entry_points->device;
    const char* name = settings->device.Name && *settings->device.Name ? settings->device.Name : "Shared";
    const size_t length = strlen(name);

    drive_device* drive = calloc(1, sizeof(*drive));
    if (!drive) return CHANNEL_RC_NO_MEMORY;
    drive->rdp = ((rdp_context*) entry_points->rdpcontext)->rdp;
    drive->label = strdup(name);
    drive->device.type = RDPDR_DTYP_FILESYSTEM;
    drive->device.IRPRequest = drive_irp_request;
    drive->device.Free = drive_free;
    drive->device.data = Stream_New(NULL, length + 1);
    drive->queue = MessageQueue_New(NULL);
    if (!drive->label || !drive->device.data || !drive->queue) {
        drive_free(&drive->device);
        return CHANNEL_RC_NO_MEMORY;
    }
    drive->device.name = drive->label;
    MessageQueue_Object(drive->queue)->fnObjectFree = discard_irp;

    for (size_t i = 0; i <= length; i++)
        Stream_Write_UINT8(drive->device.data, name[i] < 0 ? '_' : (BYTE) name[i]);

    const UINT status = entry_points->RegisterDevice(entry_points->devman, &drive->device);
    if (status != CHANNEL_RC_OK) {
        drive_free(&drive->device);
        return status;
    }
    drive->thread = CreateThread(NULL, 0, drive_thread, drive, 0, NULL);
    return drive->thread ? CHANNEL_RC_OK : ERROR_INTERNAL_ERROR;
}

BOOL rdp_drive_configure(rdpSettings* settings, const char* name) {
    const char* args[] = { name, "/nonexistent" };
    RDPDR_DEVICE* device = freerdp_device_new(RDPDR_DTYP_FILESYSTEM, 2, args);
    if (!device) return FALSE;
    if (!freerdp_device_collection_add(settings, device)) {
        freerdp_device_free(device);
        return FALSE;
    }
    return freerdp_settings_set_bool(settings, FreeRDP_DeviceRedirection, TRUE);
}
