/* SPDX-FileCopyrightText: Ingo Ruhnke <grumbel@gmail.com> */

#define _GNU_SOURCE
#include "dos.h"

#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static int make_directories(char *path)
{
    for (char *end = path + 1; *end; ++end) {
        if (*end != '/')
            continue;
        *end = '\0';
        int result = mkdir(path, 0700);
        *end = '/';
        if (result < 0 && errno != EEXIST)
            return -1;
    }
    if (mkdir(path, 0700) < 0 && errno != EEXIST)
        return -1;
    return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

static int open_user_dir(const char *variable, const char *fallback)
{
    const char *base = getenv(variable);
    if (!base || *base != '/') {
        base = getenv("HOME");
    } else {
        fallback = "";
    }
    if (!base || *base != '/') {
        fprintf(stderr, "stunt-sdl3: %s and HOME do not specify an absolute directory\n",
                variable);
        return -1;
    }

    size_t length = strlen(base) + strlen(fallback) + 1;
    char *path = malloc(length);
    if (!path) {
        fprintf(stderr, "stunt-sdl3: could not allocate the %s path\n", variable);
        return -1;
    }
    snprintf(path, length, "%s%s", base, fallback);
    int parent = make_directories(path);
    int directory = -1;
    if (parent >= 0) {
        if (mkdirat(parent, "stunt-island", 0700) == 0 || errno == EEXIST)
            directory = openat(parent, "stunt-island",
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = errno;
        close(parent);
        errno = error;
    }
    if (directory < 0)
        fprintf(stderr, "stunt-sdl3: could not open storage under '%s': %s\n",
                path, strerror(errno));
    free(path);
    return directory;
}

bool dos_open_user_dirs(int *config, int *state)
{
    *config = open_user_dir("XDG_CONFIG_HOME", "/.config");
    if (*config < 0)
        return false;
    *state = open_user_dir("XDG_STATE_HOME", "/.local/state");
    if (*state >= 0)
        return true;
    close(*config);
    return false;
}

static uint32_t linear(uint16_t segment, uint16_t offset)
{
    return (uint32_t)segment * 16 + offset;
}

/* The assets and user directories share the mounted drive C:. */
static char *mounted_path(char *path)
{
    if (*path && path[1] == ':') {
        if (*path != 'C' && *path != 'c')
            return NULL;
        path += 2;
    }

    while (*path == '\\' || *path == '/')
        ++path;
    return path;
}

static bool dos_name(const char *path, size_t length, char name[13])
{
    if (length == 0 || length >= 13)
        return false;

    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)path[i];
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        /* Accept the punctuation DOS allows, e.g. 'TEMP.$$$'. */
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              (c && strchr(".!#$%&'()-@^_`{}~", c))))
            return false;
        name[i] = (char)c;
    }
    name[length] = '\0';
    return strcmp(name, ".") && strcmp(name, "..");
}

static bool config_path(const char *path)
{
    return !strcasecmp(path, "GAME.CFG") || !strcasecmp(path, "GAME.VAR");
}

/* The set designer saves the scene here before a take, and the take setup
   loads it back. */
static bool temp_scene_path(const char *path)
{
    const char name[] = "SETS\\TEMP.$$$";
    for (size_t i = 0; i < sizeof(name); ++i) {
        char c = path[i] == '/' ? '\\' : path[i];
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        if (c != name[i])
            return false;
    }
    return true;
}

static int open_parent(int root, const char *path, char name[13], bool create)
{
    size_t length = strcspn(path, "\\/");
    if (!dos_name(path, length, name)) {
        errno = EINVAL;
        return -1;
    }
    if (!path[length])
        return openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (create && mkdirat(root, name, 0700) < 0 && errno != EEXIST)
        return -1;
    int directory = openat(root, name, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0)
        return -1;
    int parent = open_parent(directory, path + length + 1, name, create);
    int error = errno;
    close(directory);
    errno = error;
    return parent;
}

static int open_file(int root, const char *path, int flags)
{
    char name[13];
    int parent = open_parent(root, path, name, false);
    if (parent < 0)
        return -1;
    int file = openat(parent, name, flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    int error = errno;
    close(parent);
    errno = error;
    return file;
}

static int open_config_default(const char *path)
{
    const char *dirs = getenv("XDG_CONFIG_DIRS");
    if (!dirs || !*dirs)
        dirs = "/etc/xdg";
    while (*dirs) {
        size_t length = strcspn(dirs, ":");
        if (*dirs == '/') {
            char *base = strndup(dirs, length);
            if (!base)
                return -1;
            int parent = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            free(base);
            if (parent >= 0) {
                int directory = openat(parent, "stunt-island",
                                       O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                close(parent);
                if (directory >= 0) {
                    int file = open_file(directory, path, O_RDONLY);
                    close(directory);
                    if (file >= 0) {
                        struct stat status;
                        if (fstat(file, &status) == 0 && S_ISREG(status.st_mode))
                            return file;
                        close(file);
                    }
                }
            }
        }
        dirs += length;
        if (*dirs)
            ++dirs;
    }
    errno = ENOENT;
    return -1;
}

static int open_default(const Dos *dos, const char *path)
{
    if (config_path(path)) {
        int file = open_config_default(path);
        if (file >= 0 || errno != ENOENT)
            return file;
    }
    return open_file(dos->root, path, O_RDONLY);
}

/* Publish a complete copy without replacing another process's user file. */
static int copy_default(int source, int parent, const char *name)
{
    struct stat status;
    if (fstat(source, &status) < 0)
        return -1;
    if (!S_ISREG(status.st_mode)) {
        errno = EACCES;
        return -1;
    }

    char temporary[64];
    snprintf(temporary, sizeof(temporary), "/proc/self/fd/%d/.stunt-XXXXXX", parent);
    int file = mkstemp(temporary);
    if (file < 0)
        return -1;
    int result = 0;
    char buffer[4096];
    ssize_t count;
    int error;
    while ((count = read(source, buffer, sizeof(buffer))) > 0) {
        for (ssize_t offset = 0; offset < count;) {
            ssize_t written = write(file, buffer + offset, (size_t)(count - offset));
            if (written < 0) {
                result = -1;
                goto done;
            }
            offset += written;
        }
    }
    result = count < 0 ? -1 : 0;
done:
    error = errno;
    if (close(file) < 0 && result == 0) {
        result = -1;
        error = errno;
    }
    if (result == 0) {
        if (renameat2(AT_FDCWD, temporary, parent, name, RENAME_NOREPLACE) == 0)
            return 0;
        error = errno;
        if (error != EEXIST)
            result = -1;
    }
    unlink(temporary);
    errno = error;
    return result;
}

static int open_user_parent(const Dos *dos, int root, const char *path, char name[13])
{
    int parent = open_parent(root, path, name, false);
    if (parent >= 0 || errno != ENOENT)
        return parent;

    /* Mirror an existing asset directory when first writing into it. */
    int legacy = open_parent(dos->root, path, name, false);
    if (legacy < 0)
        return -1;
    close(legacy);
    return open_parent(root, path, name, true);
}

static int open_writable(const Dos *dos, int root, const char *path, int flags, bool create)
{
    char name[13];
    int parent = open_user_parent(dos, root, path, name);
    if (parent < 0)
        return -1;

    flags |= O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    int file = openat(parent, name, flags | (create ? O_CREAT : 0), 0600);
    if (file < 0 && errno == ENOENT && !create) {
        int source = open_default(dos, path);
        if (source >= 0) {
            int result = copy_default(source, parent, name);
            int error = errno;
            close(source);
            errno = error;
            if (result == 0)
                file = openat(parent, name, flags);
        }
    }
    int error = errno;
    close(parent);
    errno = error;
    return file;
}

static void fail(DosRegs *regs, uint16_t code)
{
    regs->flags |= 1;
    regs->ax = code;
}

static void file_error(DosRegs *regs, const char *operation, const char *path, int error)
{
    uint16_t code;
    switch (error) {
    case ENOENT: code = 2; break;
    case EINVAL:
    case ENOTDIR: code = 3; break;
    case EMFILE:
    case ENFILE: code = 4; break;
    default: code = 5; break;
    }
    fail(regs, code);
    if (code == 5 || error == EINVAL)
        fprintf(stderr, "stunt-sdl3: DOS %02u while trying to %s '%s': %s\n",
                code, operation, path, strerror(error));
}

static bool read_guest_path(uc_engine *cpu, const DosRegs *regs, char path[128])
{
    for (size_t i = 0; i < 128; ++i) {
        if (uc_mem_read(cpu, linear(regs->ds, (uint16_t)(regs->dx + i)),
                        path + i, 1) != UC_ERR_OK)
            return false;
        if (path[i] == '\0')
            return true;
    }
    return false;
}

static void dos_open(Dos *dos, uc_engine *cpu, DosRegs *regs, bool create)
{
    unsigned handle = 5;
    while (handle < DOS_FILE_HANDLES && dos->files[handle])
        ++handle;
    if (handle == DOS_FILE_HANDLES) {
        fail(regs, 4);
        return;
    }

    char path[128];
    if (!read_guest_path(cpu, regs, path)) {
        fail(regs, 3);
        return;
    }
    char *relative = mounted_path(path);
    if (!relative) {
        fail(regs, 15);
        return;
    }
    unsigned access = create ? 2 : regs->ax & 7;
    if (access > 2) {
        fail(regs, 12);
        return;
    }
    const int access_flags[] = { O_RDONLY, O_WRONLY, O_RDWR };
    const char *const modes[] = { "rb", "wb", "r+b" };
    const char *operation = create ? "create" : access ? "open for writing" : "open";
    bool config = config_path(relative);
    int root = config ? dos->config_root : dos->state_root;
    bool temp_scene = dos->temp_scene && temp_scene_path(relative);
    if (temp_scene && access)
        dos->temp_scene = NULL;
    int file = temp_scene && !access
                   ? open(dos->temp_scene, O_RDONLY | O_NONBLOCK | O_CLOEXEC)
               : access ? open_writable(dos, root, relative, access_flags[access], create)
                        : open_file(root, relative, O_RDONLY);
    if (!access && file < 0 && (errno == ENOENT || (config && errno == EACCES)))
        file = open_default(dos, relative);
    if (file < 0) {
        file_error(regs, operation, path, errno);
        return;
    }
    struct stat status;
    FILE *stream = NULL;
    if (fstat(file, &status) == 0) {
        if (!S_ISREG(status.st_mode) || (access && status.st_nlink != 1)) {
            errno = EACCES;
        } else if (!create || ftruncate(file, 0) == 0) {
            stream = fdopen(file, modes[access]);
        }
    }
    if (!stream) {
        int error = errno;
        close(file);
        file_error(regs, operation, path, error);
        return;
    }
    dos->files[handle] = stream;
    memcpy(dos->file_paths[handle], path, strlen(path) + 1);
    dos->config_handles[handle] = access != 1 && !create && !strcasecmp(relative, "GAME.CFG");
    regs->ax = (uint16_t)handle;
}

static void dos_mkdir(Dos *dos, uc_engine *cpu, DosRegs *regs)
{
    char path[128];
    if (!read_guest_path(cpu, regs, path)) {
        fail(regs, 3);
        return;
    }
    char *relative = mounted_path(path);
    if (!relative) {
        fail(regs, 15);
        return;
    }
    char name[13];
    int parent = open_user_parent(dos, dos->state_root, relative, name);
    if (parent < 0) {
        file_error(regs, "open parent directory of", path, errno);
        return;
    }

    if (mkdirat(parent, name, 0700) != 0) {
        int error = errno;
        if (error == EEXIST)
            fail(regs, 5); /* Stunt Island probes and attempts mkdir on an existing PILOTS. */
        else
            file_error(regs, "create directory", path, error);
    }
    close(parent);
}

static bool dos_file(Dos *dos, uc_engine *cpu, DosRegs *regs, unsigned function)
{
    if (regs->bx >= DOS_FILE_HANDLES || !dos->files[regs->bx]) {
        fail(regs, 6);
        return true;
    }
    FILE *file = dos->files[regs->bx];
    const char *path = dos->file_paths[regs->bx];
    if (function == 0x3e) {
        dos->files[regs->bx] = NULL;
        if (fclose(file))
            file_error(regs, "close", path, errno);
        return true;
    }
    if (function == 0x42) {
        unsigned whence = regs->ax & 0xff;
        int32_t offset = (int32_t)(((uint32_t)regs->cx << 16) | regs->dx);
        long position = -1;
        if (whence <= 2 && fseek(file, offset, (int[]){SEEK_SET, SEEK_CUR, SEEK_END}[whence]) == 0)
            position = ftell(file);
        if (position < 0 || (unsigned long)position > UINT32_MAX) {
            fail(regs, 1);
        } else {
            regs->ax = (uint16_t)position;
            regs->dx = (uint16_t)((unsigned long)position >> 16);
        }
        return true;
    }

    bool writing = function == 0x40;
    if (writing && regs->cx == 0) {
        long position = ftell(file);
        if (position < 0 || fflush(file) != 0 || ftruncate(fileno(file), position) != 0)
            file_error(regs, "resize", path, errno);
        else
            regs->ax = 0;
        return true;
    }

    uint8_t buffer[4096];
    unsigned remaining = regs->cx;
    if (remaining > 0x10000u - regs->dx)
        remaining = 0x10000u - regs->dx;
    uint32_t address = linear(regs->ds, regs->dx);
    regs->ax = 0;
    while (remaining) {
        size_t count = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        size_t actual;
        if (writing) {
            if (uc_mem_read(cpu, address, buffer, count) != UC_ERR_OK)
                return false;
            actual = fwrite(buffer, 1, count, file);
        } else {
            bool config_start = dos->gamepad_config && dos->config_handles[regs->bx] &&
                                ftell(file) == 0;
            actual = fread(buffer, 1, count, file);
            /* Device 0 is a joystick; device 3 adds joystick B's throttle. */
            if (config_start && actual && buffer[0] < 3)
                buffer[0] = 0;
            if (actual && uc_mem_write(cpu, address, buffer, actual) != UC_ERR_OK)
                return false;
        }
        regs->ax += (uint16_t)actual;
        if (actual < count)
            break;
        remaining -= (unsigned)actual;
        address += (uint32_t)actual;
    }
    if (ferror(file))
        file_error(regs, writing ? "write" : "read", path, errno);
    return true;
}

static bool dos_vector(uc_engine *cpu, DosRegs *regs, unsigned function)
{
    unsigned address = (regs->ax & 0xff) * 4;
    if (function == 0x25) {
        uint8_t vector[] = { (uint8_t)regs->dx, (uint8_t)(regs->dx >> 8),
                             (uint8_t)regs->ds, (uint8_t)(regs->ds >> 8) };
        return uc_mem_write(cpu, address, vector, sizeof(vector)) == UC_ERR_OK;
    }

    uint8_t vector[4];
    if (uc_mem_read(cpu, address, vector, sizeof(vector)) != UC_ERR_OK)
        return false;
    regs->bx = (uint16_t)(vector[0] | (vector[1] << 8));
    regs->es = (uint16_t)(vector[2] | (vector[3] << 8));
    return true;
}

static void close_search(Dos *dos)
{
    for (size_t i = 0; i < DOS_SEARCH_ROOTS; ++i) {
        if (dos->search[i])
            closedir(dos->search[i]);
        dos->search[i] = NULL;
    }
}

static bool dos_find_next(Dos *dos, uc_engine *cpu, DosRegs *regs)
{
    for (size_t i = 0; i < DOS_SEARCH_ROOTS; ++i) {
        DIR *search = dos->search[i];
        struct dirent *item;
        while (search && (item = readdir(search))) {
            const char *name = item->d_name;
            if (*name == '.' || strlen(name) > 12 || fnmatch(dos->pattern, name, 0))
                continue;
            bool config = dos->search_at_root && config_path(name);
            if ((i == 0 && !config) || (i == 1 && config))
                continue;

            struct stat status;
            DIR *overlay = dos->search[config ? 0 : 1];
            if (i == 2 && overlay &&
                fstatat(dirfd(overlay), name, &status, AT_SYMLINK_NOFOLLOW) == 0)
                continue;
            if (fstatat(dirfd(search), name, &status, AT_SYMLINK_NOFOLLOW) != 0)
                continue;
            bool directory = S_ISDIR(status.st_mode);
            if (directory ? !(dos->search_attributes & 0x10) : !S_ISREG(status.st_mode))
                continue;

            uint8_t result[43] = {0};
            result[21] = directory ? 0x10 : 0x20;
            uint32_t size = (uint32_t)status.st_size;
            for (unsigned byte = 0; byte < 4; ++byte)
                result[26 + byte] = (uint8_t)(size >> (8 * byte));
            memcpy(result + 30, name, strlen(name) + 1);
            return uc_mem_write(cpu, dos->dta, result, sizeof(result)) == UC_ERR_OK;
        }
    }

    fail(regs, 18);
    return true;
}

static bool dos_find_first(Dos *dos, uc_engine *cpu, DosRegs *regs)
{
    close_search(dos);

    char path[128];
    if (!read_guest_path(cpu, regs, path))
        return false;
    char *relative = mounted_path(path);
    if (!relative) {
        fail(regs, 15);
        return true;
    }
    for (char *character = relative; *character; ++character) {
        if (*character >= 'a' && *character <= 'z')
            *character -= 'a' - 'A';
        else if (*character == '/')
            *character = '\\';
    }

    char *pattern = strrchr(relative, '\\');
    dos->search_at_root = !pattern;
    if (pattern)
        *pattern++ = '\0';
    else
        pattern = relative;
    if (strlen(pattern) >= sizeof(dos->pattern)) {
        fail(regs, 18);
        return true;
    }

    const int roots[] = { dos->config_root, dos->state_root, dos->root };
    for (size_t i = dos->search_at_root ? 0 : 1; i < DOS_SEARCH_ROOTS; ++i) {
        int directory = dos->search_at_root
                        ? openat(roots[i], ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC)
                        : open_file(roots[i], relative, O_RDONLY | O_DIRECTORY);
        if (directory < 0)
            continue;
        dos->search[i] = fdopendir(directory);
        if (!dos->search[i])
            close(directory);
    }
    strcpy(dos->pattern, !strcmp(pattern, "*.*") ? "*" : pattern);
    dos->search_attributes = regs->cx;
    return dos_find_next(dos, cpu, regs);
}

bool dos_interrupt(Dos *dos, uc_engine *cpu, DosRegs *regs)
{
    unsigned function = regs->ax >> 8;
    regs->flags &= ~1u;
    switch (function) {
    case 0x0e:
        if ((regs->dx & 0xff) == 2)
            dos->drive = 2;
        regs->ax = (regs->ax & 0xff00) | 3;
        return true;
    case 0x19:
        regs->ax = (regs->ax & 0xff00) | dos->drive;
        return true;
    case 0x1a:
        dos->dta = linear(regs->ds, regs->dx);
        return true;
    case 0x25:
    case 0x35:
        return dos_vector(cpu, regs, function);
    case 0x36: {
        struct statvfs space;
        unsigned drive = regs->dx & 0xff;
        if ((drive != 0 && drive != 3) || fstatvfs(dos->state_root, &space) != 0) {
            regs->ax = 0xffff;
            return true;
        }
        uint64_t unit = space.f_frsize;
        uint64_t available = unit * space.f_bavail / 4096;
        uint64_t total = unit * space.f_blocks / 4096;
        regs->ax = 8;
        regs->bx = available > UINT16_MAX ? UINT16_MAX : (uint16_t)available;
        regs->cx = 512;
        regs->dx = total > UINT16_MAX ? UINT16_MAX : (uint16_t)total;
        return true;
    }
    case 0x39:
        dos_mkdir(dos, cpu, regs);
        return true;
    case 0x3c:
        dos_open(dos, cpu, regs, true);
        return true;
    case 0x3d:
        dos_open(dos, cpu, regs, false);
        return true;
    case 0x3e:
    case 0x3f:
    case 0x40:
    case 0x42:
        return dos_file(dos, cpu, regs, function);
    case 0x47: {
        unsigned drive = regs->dx & 0xff;
        if (drive != 0 && drive != 3) {
            fail(regs, 15);
            return true;
        }
        uint16_t offset;
        if (uc_reg_read(cpu, UC_X86_REG_SI, &offset) != UC_ERR_OK)
            return false;
        const uint8_t root = 0;
        regs->ax = 0x0100;
        return uc_mem_write(cpu, linear(regs->ds, offset), &root, sizeof(root)) == UC_ERR_OK;
    }
    case 0x48:
        if (regs->bx > dos->end - dos->next_segment) {
            regs->bx = dos->end - dos->next_segment;
            fail(regs, 8);
        } else {
            regs->ax = dos->next_segment;
            dos->next_segment += regs->bx;
        }
        return true;
    case 0x4a:
        if (regs->es != dos->psp || regs->bx > dos->end - dos->psp) {
            fail(regs, 8);
        } else {
            dos->next_segment = (uint16_t)(dos->psp + regs->bx);
        }
        return true;
    case 0x4e:
        return dos_find_first(dos, cpu, regs);
    case 0x4f:
        return dos_find_next(dos, cpu, regs);
    case 0x58:
        switch (regs->ax & 0xff) {
        case 0: regs->ax = dos->strategy; return true;
        case 1: dos->strategy = regs->bx; return true;
        case 2: regs->ax = dos->umb; return true;
        case 3: dos->umb = regs->bx; return true;
        default: return false;
        }
    default:
        return false;
    }
}

bool dos_clone_readonly(const Dos *source, Dos *destination)
{
    *destination = *source;
    memset(destination->files, 0, sizeof(destination->files));
    memset(destination->search, 0, sizeof(destination->search));

    for (size_t i = 0; i < DOS_FILE_HANDLES; ++i) {
        FILE *file = source->files[i];
        if (!file)
            continue;

        int fd = fileno(file);
        int flags = fcntl(fd, F_GETFL);
        long position = ftell(file);
        if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || position < 0)
            goto failed;

        /* Opening the descriptor path retains the file with an independent offset. */
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
        FILE *copy = fopen(path, "rb");
        if (!copy)
            goto failed;
        destination->files[i] = copy;
        if (fseek(copy, position, SEEK_SET))
            goto failed;
    }

    for (size_t i = 0; i < DOS_SEARCH_ROOTS; ++i) {
        DIR *search = source->search[i];
        if (!search)
            continue;
        long position = telldir(search);
        if (position < 0)
            goto failed;
        int fd = openat(dirfd(search), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0)
            goto failed;
        destination->search[i] = fdopendir(fd);
        if (!destination->search[i]) {
            close(fd);
            goto failed;
        }
        seekdir(destination->search[i], position);
    }

    return true;

failed:
    dos_close_files(destination);
    return false;
}

void dos_close_files(Dos *dos)
{
    close_search(dos);
    for (size_t i = 0; i < DOS_FILE_HANDLES; ++i) {
        if (dos->files[i])
            fclose(dos->files[i]);
    }
}
