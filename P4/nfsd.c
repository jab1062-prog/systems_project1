#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct OpenFile
{
    uintmax_t id;
    int fd;
    char mode;
    dev_t device;
    ino_t inode;
    struct OpenFile *client_next;
    struct OpenFile *global_next;
} OpenFile;

static int directory;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static OpenFile *open_files;

static ssize_t read_retry(int fd, void *buffer, size_t length)
{
    ssize_t count;

    do
    {
        count = read(fd, buffer, length);
    }
    while (count < 0 && errno == EINTR);

    return count;
}

static int write_all(int fd, const void *buffer, size_t length)
{
    const char *next = buffer;

    while (length != 0)
    {
        size_t chunk = length < 8192 ? length : 8192;
        ssize_t count = write(fd, next, chunk);

        if (count < 0 && errno == EINTR)
        {
            continue;
        }

        if (count <= 0)
        {
            return -1;
        }

        next += count;
        length -= (size_t)count;
    }

    return 0;
}

static int reply(int socket_fd, const char *message)
{
    return write_all(socket_fd, message, strlen(message));
}

static int send_text(int socket_fd, const void *body, size_t length)
{
    char header[64];
    int count = snprintf(header, sizeof header, "TX|%zu|", length);

    if (write_all(socket_fd, header, (size_t)count) < 0 ||
        write_all(socket_fd, body, length) < 0)
    {
        return -1;
    }

    return reply(socket_fd, "|");
}

static int field(FILE *input, char *value, size_t capacity)
{
    int byte, valid = 1;
    size_t length = 0;

    while ((byte = fgetc(input)) != EOF && byte != '|')
    {
        if (byte == 0 || length == capacity - 1)
        {
            valid = 0;
        }
        else
        {
            value[length++] = (char)byte;
        }
    }

    value[length] = '\0';

    return byte == EOF ? -1 : valid;
}

static int append_digit(uintmax_t *value, int byte)
{
    if (byte < '0' || byte > '9' ||
        *value > (UINTMAX_MAX - (unsigned)(byte - '0')) / 10)
    {
        return 0;
    }

    *value = 10 * *value + (unsigned)(byte - '0');

    return 1;
}

static int number(FILE *input, uintmax_t *value)
{
    int byte, valid = 1, seen = 0;

    *value = 0;

    while ((byte = fgetc(input)) != EOF && byte != '|')
    {
        seen = 1;

        if (!append_digit(value, byte))
        {
            valid = 0;
        }
    }

    return byte == EOF ? -1 : valid && seen;
}

static char status(const struct stat *info)
{
    for (OpenFile *file = open_files; file; file = file->global_next)
    {
        if (file->device == info->st_dev && file->inode == info->st_ino)
        {
            return file->mode == 'R' ? 'r' : 'w';
        }
    }

    return '-';
}

static const char *add_file(OpenFile **client, uintmax_t id, char mode,
                            const char *name)
{
    OpenFile *file = malloc(sizeof *file);

    if (!file)
    {
        return "ER|00|";
    }

    const char *result = "ER|10|";
    int flags = mode == 'R' ? O_RDONLY : O_WRONLY | O_CREAT;
    struct stat info;

    pthread_mutex_lock(&lock);

    int fd = openat(directory, name, flags | O_NOFOLLOW | O_NONBLOCK, 0666);

    if (fd < 0)
    {
        if (errno == ENOENT)
        {
            result = "ER|11|";
        }
    }
    else if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode))
    {
        char state = status(&info);

        if (state == 'w')
        {
            result = "ER|14|";
        }
        else if (state == 'r' && mode == 'W')
        {
            result = "ER|13|";
        }
        else if (mode == 'R' || ftruncate(fd, 0) == 0)
        {
            *file = (OpenFile){id, fd, mode, info.st_dev, info.st_ino, *client, open_files};

            *client = file;
            open_files = file;
            result = "OK|";
            fd = -1;
            file = NULL;
        }
    }

    if (fd >= 0)
    {
        close(fd);
    }

    pthread_mutex_unlock(&lock);

    free(file);

    return result;
}
static void remove_file(OpenFile **slot)
{
    OpenFile *file = *slot;

    pthread_mutex_lock(&lock);

    OpenFile **global = &open_files;

    while (*global != file)
    {
        global = &(*global)->global_next;
    }

    *global = file->global_next;

    close(file->fd);

    pthread_mutex_unlock(&lock);

    *slot = file->client_next;

    free(file);
}

static int list_files(int socket_fd)
{
    char *body = NULL;
    size_t length = 0;

    FILE *output = open_memstream(&body, &length);

    if (!output)
    {
        return reply(socket_fd, "ER|00|");
    }

    pthread_mutex_lock(&lock);

    int fd = openat(directory, ".", O_RDONLY | O_DIRECTORY);
    DIR *entries = fd < 0 ? NULL : fdopendir(fd);
    int failed = entries == NULL;

    if (!entries && fd >= 0)
    {
        close(fd);
    }

    while (!failed)
    {
        errno = 0;

        struct dirent *entry = readdir(entries);

        if (!entry)
        {
            failed = errno != 0;
            break;
        }

        struct stat info;

        if (fstatat(directory, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(info.st_mode) &&
            fprintf(output, "%c %s\n", status(&info), entry->d_name) < 0)
        {
            failed = 1;
        }
    }

    if (entries)
    {
        closedir(entries);
    }

    pthread_mutex_unlock(&lock);

    if (fclose(output) != 0)
    {
        failed = 1;
    }

    int result = failed ? reply(socket_fd, "ER|10|")
                        : send_text(socket_fd, body, length);

    free(body);

    return result;
}

static OpenFile **find_slot(OpenFile **client, uintmax_t id)
{
    while (*client && (*client)->id != id)
    {
        client = &(*client)->client_next;
    }

    return client;
}

static int malformed_and_close(int socket_fd)
{
    reply(socket_fd, "ER|01|");

    return -1;
}

static int handle_open(FILE *input, int socket_fd, OpenFile **client)
{
    char mode[2], name[256];
    uintmax_t id;

    int mode_ok = field(input, mode, sizeof mode);
    int id_ok = number(input, &id);
    int name_ok = field(input, name, sizeof name);

    if (mode_ok < 0 || id_ok < 0 || name_ok < 0)
    {
        return malformed_and_close(socket_fd);
    }

    if (!mode_ok || !id_ok || !name_ok || (mode[0] != 'R' && mode[0] != 'W') ||
        name[0] == '\0' || strchr(name, '/') || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0 || *find_slot(client, id))
    {
        return reply(socket_fd, "ER|01|");
    }

    return reply(socket_fd, add_file(client, id, mode[0], name));
}

static int handle_write(FILE *input, int socket_fd, OpenFile *file, int id_ok, uintmax_t length)
{
    const char *error = NULL;

    if (!id_ok)
    {
        error = "ER|01|";
    }
    else if (!file || file->mode != 'W')
    {
        error = "ER|12|";
    }

    unsigned char *body = NULL;

    if (!error && length > 0)
    {
        if (length <= SIZE_MAX)
        {
            body = malloc((size_t)length);
        }

        if (!body)
        {
            error = "ER|00|";
        }
    }

    unsigned char discard[8192];
    uintmax_t received = 0;

    while (received < length)
    {
        size_t chunk = length - received < sizeof discard
                     ? (size_t)(length - received) : sizeof discard;

        void *target = body ? body + (size_t)received : discard;

        if (fread(target, 1, chunk, input) != chunk)
        {
            break;
        }

        received += chunk;
    }

    int result;

    if (received != length || fgetc(input) != '|')
    {
        result = malformed_and_close(socket_fd);
    }
    else if (error)
    {
        result = reply(socket_fd, error);
    }
    else if (write_all(file->fd, body, (size_t)length) < 0)
    {
        result = reply(socket_fd, "ER|10|");
    }
    else
    {
        result = reply(socket_fd, "OK|");
    }

    free(body);

    return result;
}
static int handle_request(FILE *input, int socket_fd, OpenFile **client)
{
    char type[3];

    int type_ok = field(input, type, sizeof type);

    if (type_ok < 0)
    {
        return -1;
    }

    if (!type_ok)
    {
        return reply(socket_fd, "ER|01|");
    }

    if (strcmp(type, "LI") == 0)
    {
        return list_files(socket_fd);
    }

    if (strcmp(type, "OP") == 0)
    {
        return handle_open(input, socket_fd, client);
    }

    int closing = strcmp(type, "CL") == 0;
    int reading = strcmp(type, "RE") == 0;
    int writing = strcmp(type, "WR") == 0;

    if (!closing && !reading && !writing)
    {
        return reply(socket_fd, "ER|01|");
    }

    uintmax_t id, length;

    int id_ok = number(input, &id);

    if (id_ok < 0)
    {
        return malformed_and_close(socket_fd);
    }

    OpenFile **slot = find_slot(client, id);

    if (closing)
    {
        if (!id_ok)
        {
            return reply(socket_fd, "ER|01|");
        }

        if (!*slot)
        {
            return reply(socket_fd, "ER|12|");
        }

        remove_file(slot);

        return reply(socket_fd, "OK|");
    }

    int length_ok = number(input, &length);

    if (length_ok < 0 || (writing && !length_ok))
    {
        return malformed_and_close(socket_fd);
    }

    if (writing)
    {
        return handle_write(input, socket_fd, *slot, id_ok, length);
    }

    if (!id_ok || !length_ok)
    {
        return reply(socket_fd, "ER|01|");
    }

    if (!*slot || (*slot)->mode != 'R')
    {
        return reply(socket_fd, "ER|12|");
    }

    unsigned char body[8192];

    size_t requested = length < sizeof body ? (size_t)length : sizeof body;

    ssize_t count = read_retry((*slot)->fd, body, requested);

    return count < 0 ? reply(socket_fd, "ER|10|")
                     : send_text(socket_fd, body, (size_t)count);
}

static void *serve_client(void *argument)
{
    int socket_fd = *(int *)argument;

    free(argument);

    FILE *input = fdopen(socket_fd, "r");

    if (!input)
    {
        close(socket_fd);
        return NULL;
    }

    OpenFile *client = NULL;

    while (handle_request(input, socket_fd, &client) == 0)
    {
        ;
    }

    while (client)
    {
        remove_file(&client);
    }

    fclose(input);

    return NULL;
}

int main(int argc, char **argv)
{
    uintmax_t port = 0;

    if (argc != 3)
    {
        fprintf(stderr, "Usage: %s PORT DIRECTORY\n", argv[0]);
        return EXIT_FAILURE;
    }

    for (const char *digit = argv[1]; *digit; digit++)
    {
        if (!append_digit(&port, *digit) || port > 65535)
        {
            fprintf(stderr, "Invalid TCP port\n");
            return EXIT_FAILURE;
        }
    }

    if (port == 0)
    {
        fprintf(stderr, "Invalid TCP port\n");
        return EXIT_FAILURE;
    }

    directory = open(argv[2], O_RDONLY | O_DIRECTORY);

    if (directory < 0)
    {
        perror(argv[2]);
        return EXIT_FAILURE;
    }

    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
    {
        perror("signal");
        close(directory);
        return EXIT_FAILURE;
    }

    int listener = socket(AF_INET, SOCK_STREAM, 0);

    if (listener < 0)
    {
        perror("socket");
        close(directory);
        return EXIT_FAILURE;
    }

    int reuse = 1;

    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t)port),
        .sin_addr.s_addr = htonl(INADDR_ANY)
    };

    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof address) < 0 ||
        listen(listener, SOMAXCONN) < 0)
    {
        perror("listen setup");
        close(listener);
        close(directory);
        return EXIT_FAILURE;
    }

    while(true)
    {
        int socket_fd = accept(listener, NULL, NULL);

        if (socket_fd < 0)
        {
            if (errno == EINTR || errno == ECONNABORTED)
            {
                continue;
            }

            perror("accept");
            break;
        }

        int *argument = malloc(sizeof *argument);

        if (!argument)
        {
            close(socket_fd);
            continue;
        }

        *argument = socket_fd;

        pthread_t thread;

        if (pthread_create(&thread, NULL, serve_client, argument) == 0)
        {
            pthread_detach(thread);
        }
        else
        {
            free(argument);
            close(socket_fd);
        }
    }

    close(listener);

    return EXIT_FAILURE;
}
