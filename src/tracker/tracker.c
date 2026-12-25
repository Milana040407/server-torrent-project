#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <ctype.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define TRACKER_PORT 9000
#define BACKLOG 10

#define MAX_MESSAGE 1024
#define MAX_FILES 256
#define MAX_PEERS 128
#define MAX_FILENAME 256
#define HASH_SIZE 65

typedef struct {
    char ip[16];
    uint16_t port;
} PeerInfo;

typedef struct {
    char name[MAX_FILENAME];
    uint64_t size;
    char hash[HASH_SIZE];

    PeerInfo peers[MAX_PEERS];
    int peer_count;
} FileEntry;

FileEntry files[MAX_FILES];
int file_count = 0;

// отправка ответа клиенту: send() тоже может отправить меньше байтов, чем мы попросили. Поэтому повторяем отправку, пока не передадим всё сообщение.
int send_all(int fd, const void *buffer, size_t size)
{
    const char *ptr = buffer;
    size_t sent = 0;

    while (sent < size) {
        ssize_t n = send(fd, ptr + sent, size - sent, MSG_NOSIGNAL); // MSG_NOSIGNAL не позволяет процессу завершиться из-за SIGPIPE(потоковый сокет может быть закрыт
        // на другом конце), если клиент неожиданно завершился

        if (n > 0) {
            sent += (size_t)n;
        } else if (n == -1 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }

    return 0;
}

// Чтение данных до \n
ssize_t read_line(int fd, char *buffer, size_t max_size)
{
    size_t i = 0;

    while (i < max_size - 1) {
        char c;

        ssize_t n = read(fd, &c, 1);

        if (n == 0) {
            break;  // Клиент закрыл соединение
        }

        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }

            return -1;
        }

        if (c == '\n') {
            break;
        }

        buffer[i++] = c;
    }

    buffer[i] = '\0';

    return (ssize_t)i;
}

// проверяет, безопасно ли имя файла
int is_valid_filename(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.') {
        return 0;
    }

    for (int i = 0; name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)name[i];

        if (!isalnum(c) && c != '.' && c != '_' && c != '-') {
            return 0;
        }
    }

    return 1;
}

// проверка SHA-256
int is_valid_hash(const char *hash)
{
    if (strlen(hash) != 64) { // хеш должен содержать ровно 64 шестнадцатеричных символа
        return 0;
    }

    for (int i = 0; hash[i] != '\0'; i++) {
        if (!isxdigit((unsigned char)hash[i])) {
            return 0;
        }
    }

    return 1;
}

// Проверка: строка состоит только из цифр
int is_digits(const char *str)
{
    if (str == NULL || str[0] == '\0') {
        return 0;
    }

    for (int i = 0; str[i] != '\0'; i++) {
        if (str[i] < '0' || str[i] > '9') {
            return 0;
        }
    }

    return 1;
}

// Поиск файла в таблице
int find_file(const char *name)
{
    for (int i = 0; i < file_count; i++) {
        if (strcmp(files[i].name, name) == 0) {
            return i;
        }
    }

    return -1;
}

// обработчик ANNOUNCE
void handle_announce(int client_fd, char *buffer, const char *ip)
{
    char *saveptr;

    // строка разбивается на отдельные токены, каждый токен — это отдельный параметр команды.
    char *cmd = strtok_r(buffer, " \t", &saveptr);
    char *name = strtok_r(NULL, " \t", &saveptr);
    char *size_str = strtok_r(NULL, " \t", &saveptr);
    char *hash = strtok_r(NULL, " \t", &saveptr);
    char *port_str = strtok_r(NULL, " \t", &saveptr);
    char *extra = strtok_r(NULL, " \t", &saveptr);

    // Проверяем количество аргументов
    if (cmd == NULL || name == NULL || size_str == NULL || hash == NULL || port_str == NULL || extra != NULL || strcmp(cmd, "ANNOUNCE") != 0) {
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    // Проверяем имя
    if (strlen(name) >= MAX_FILENAME || !is_valid_filename(name)) {
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    // Проверяем размер
    if (!is_digits(size_str)) {
        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    char *endptr;

    errno = 0;

    if (size_str[0] == '-') { // дальше используется strtoull(), которое может вернуть очень большое положительное число
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    unsigned long long size = strtoull(size_str, &endptr, 10); // преобразует строку в тип unsigned long long

    if (errno != 0 || size_str[0] == '\0' || *endptr != '\0') {
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    // Проверяем хеш
    if (!is_valid_hash(hash)) {
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    // Проверяем порт
    if (port_str[0] == '-') {
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    errno = 0;

    unsigned long port = strtoul(port_str, &endptr, 10);

    if (errno != 0 || port_str[0] == '\0' || *endptr != '\0' || port == 0 || port > 65535) {
        send_all(client_fd, "ERR invalid\n", 12);
        return;
    }

    // Ищем файл в таблице
    int index = find_file(name);

    // Если файл уже существует, проверяем размер и хеш
    if (index != -1) {
        if (files[index].size != (uint64_t)size || strcmp(files[index].hash, hash) != 0) {
            send_all(client_fd, "ERR conflict\n", 13);
            return;
        }
    } else {
        // Проверяем вместимость таблицы
        if (file_count >= MAX_FILES) {
            send_all(client_fd, "ERR full\n", 9);
            return;
        }

        index = file_count++;

        memset(&files[index], 0, sizeof(FileEntry));

        strcpy(files[index].name, name);
        strcpy(files[index].hash, hash);

        files[index].size = (uint64_t)size;
    }

    FileEntry *file = &files[index];

    // Проверяем, не объявлял ли этот пир файл раньше
    for (int i = 0; i < file->peer_count; i++) {
        if (strcmp(file->peers[i].ip, ip) == 0 && file->peers[i].port == (uint16_t)port) {
            send_all(client_fd, "OK\n", 3);
            return;
        }
    }

    // Проверяем вместимость списка пиров
    if (file->peer_count >= MAX_PEERS) {
        send_all(client_fd, "ERR full\n", 9);
        return;
    }

    // Добавляем нового пира
    PeerInfo *peer = &file->peers[file->peer_count++];

    strcpy(peer->ip, ip);
    peer->port = (uint16_t)port;

    printf("File announced: %s\n", name);
    printf("Peer: %s:%lu\n", ip, port);

    send_all(client_fd, "OK\n", 3);
}

void handle_get(int client_fd, char *buffer)
{
    char *saveptr;

    char *cmd = strtok_r(buffer, " \t", &saveptr);
    char *name = strtok_r(NULL, " \t", &saveptr);
    char *extra = strtok_r(NULL, " \t", &saveptr);

    // Проверяем количество аргументов
    if (cmd == NULL || name == NULL || extra != NULL ||
        strcmp(cmd, "GET") != 0) {

        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    // Проверяем имя файла
    if (strlen(name) >= MAX_FILENAME || !is_valid_filename(name)) {

        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    // Ищем файл
    int index = find_file(name);

    if (index == -1) {
        send_all(client_fd, "NOFILE\n", sizeof("NOFILE\n") - 1);
        return;
    }

    FileEntry *file = &files[index];

    // Формируем первую строку ответа:
    // FILE <размер> <хеш> <количество_пиров>

    char response[MAX_MESSAGE]; // Отправляем количество пиров (клиенту нужно понимать, сколько строк ему предстоит прочитать)

    int len = snprintf(response, sizeof(response), "FILE %llu %s %d\n", (unsigned long long)file->size, file->hash, file->peer_count);

    if (len < 0 || (size_t)len >= sizeof(response)) {
        return;
    }

    if (send_all(client_fd, response, (size_t)len) == -1) {
        return;
    }

    // Отправляем IP и порт каждого пира
    for (int i = 0; i < file->peer_count; i++) {

        len = snprintf(response, sizeof(response), "%s %u\n", file->peers[i].ip, file->peers[i].port);

        if (len < 0 || (size_t)len >= sizeof(response)) {
            return;
        }

        if (send_all(client_fd, response, (size_t)len) == -1) {
            return;
        }
    }
}

int main(void)
{
    // 1. Создание сокета
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);

    if (server_fd == -1) {
        perror("socket");
        return EXIT_FAILURE;
    }

    // 2. Разрешение повторного использования адреса
    int opt = 1;

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) { // SO_REUSEADDR позволяет повторно привязать сокет к адресу, который ещё может
    //  находиться в состоянии ожидания после предыдущего TCP-соединения
        perror("setsockopt");
        close(server_fd);
        return EXIT_FAILURE;
    }

    // 3. Настраивание адрес сервера
    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));

    addr.sin_family = AF_INET;
    addr.sin_port = htons(TRACKER_PORT); // преобразует номер порта в сетевой порядок байтов
    addr.sin_addr.s_addr = INADDR_ANY; // сервер принимает подключения на всех доступных IPv4-интерфейсах

    // 4. Привязка сокета к порту
    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("bind");
        close(server_fd);
        return EXIT_FAILURE;
    }

    // 5. Ожидание подключения
    if (listen(server_fd, BACKLOG) == -1) {
        perror("listen");
        close(server_fd);
        return EXIT_FAILURE;
    }

    printf("Tracker listening on port %d\n", TRACKER_PORT);

    // 6. Бесконечное принятие подключения
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len); // client_fd используется для общения с конкретным клиентом

        if (client_fd == -1) {
            if (errno == EINTR) {
                continue;
            }

            perror("accept");
            continue;
        }

        // Получаем IP клиента
        char client_ip[INET_ADDRSTRLEN];

        if (inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip)) == NULL) {

            perror("inet_ntop");
            close(client_fd);
            continue;
        }

        printf("New client: %s\n", client_ip);

        char buffer[MAX_MESSAGE];

        ssize_t n = read_line(client_fd, buffer, sizeof(buffer));

        if (n > 0) {
            char command_buffer[MAX_MESSAGE]; 
            strcpy(command_buffer, buffer);

            char *saveptr;
            char *cmd = strtok_r(command_buffer, " \t", &saveptr);

            if (cmd == NULL) {
                send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
            } else if (strcmp(cmd, "ANNOUNCE") == 0) {
                handle_announce(client_fd, buffer, client_ip);
            } else if (strcmp(cmd, "GET") == 0) {
                handle_get(client_fd, buffer);
            } else {
                send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
            }

        } else if (n == 0) {
            printf("Client disconnected\n");
        } else {
            perror("read_line");
        }

        close(client_fd);
    }

    close(server_fd);

    return EXIT_SUCCESS;
}

// ANNOUNCE <имя> <размер> <хеш> <порт>
/*
files[]
  |
  |--- FileEntry[0]
  |       |
  |       |--- name
  |       |--- size
  |       |--- hash
  |       |
  |       |--- peers[]
  |               |--- PeerInfo[0]
  |               |--- PeerInfo[1]
  |
  |--- FileEntry[1]
          |
          |--- name
          |--- size
          |--- hash
          |
          |--- peers[]

Последовательность:
1. Peer B отправляет Tracker команду GET movie.mp4.
2. Tracker возвращает адрес Peer A.
3. Peer B подключается к Peer A по TCP.
4. Peer B запрашивает определённую часть файла.
5. Peer A читает эту часть с диска и отправляет её.
6. Peer B принимает данные и записывает их в свой файл.
*/