#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <stdint.h>
#include <limits.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define PEER_PORT 9001
#define BACKLOG 10
#define MAX_MESSAGE 1024

// проверка имени файла
int is_valid_filename(const char *name)
{
    if (name == NULL || name[0] == '\0' || name[0] == '.') {
        return 0;
    }

    for (int i = 0; name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)name[i];

        if (!isalnum(c) && c != '.' &&
            c != '_' && c != '-') {
            return 0;
        }
    }

    return 1;
}

// Проверка, что строка содержит только цифры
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

// отправка всех данных
int send_all(int fd, const void *buffer, size_t size)
{
    const char *ptr = buffer;
    size_t sent = 0;

    while (sent < size) {
        ssize_t n = send(fd, ptr + sent,
                         size - sent, MSG_NOSIGNAL);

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

// обработчик PIECE
void handle_piece(int client_fd, char *buffer)
{
    char *saveptr;

    char *cmd = strtok_r(buffer, " \t", &saveptr);
    char *name = strtok_r(NULL, " \t", &saveptr);
    char *offset_str = strtok_r(NULL, " \t", &saveptr);
    char *size_str = strtok_r(NULL, " \t", &saveptr);
    char *extra = strtok_r(NULL, " \t", &saveptr);

    // Проверяем количество аргументов
    if (cmd == NULL || name == NULL ||
        offset_str == NULL || size_str == NULL ||
        extra != NULL || strcmp(cmd, "PIECE") != 0) {

        send_all(client_fd, "ERR invalid\n",
                 sizeof("ERR invalid\n") - 1);
        return;
    }

    // Проверяем имя файла
    if (strlen(name) >= MAX_MESSAGE || !is_valid_filename(name)) {
        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    // Проверяем числовые аргументы
    if (!is_digits(offset_str) || !is_digits(size_str)) {
        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    errno = 0;
    char *endptr;

    unsigned long long offset = strtoull(offset_str, &endptr, 10);

    if (errno == ERANGE || *endptr != '\0' || offset > LLONG_MAX) {
        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    errno = 0;

    unsigned long long size = strtoull(size_str, &endptr, 10);

    if (errno == ERANGE || *endptr != '\0' || size == 0 || size > SIZE_MAX) {
        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        return;
    }

    // Открываем файл
    int file_fd = open(name, O_RDONLY);

    if (file_fd == -1) {
        send_all(client_fd, "ERR not_found\n", sizeof("ERR not_found\n") - 1);
        return;
    }

    // Получаем информацию о файле
    struct stat st;

    if (fstat(file_fd, &st) == -1) {
        perror("fstat");
        close(file_fd);
        return;
    }

    // Проверяем допустимость диапазона
    if (offset > (unsigned long long)st.st_size || size > (unsigned long long)st.st_size - offset) {
        send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
        close(file_fd);
        return;
    }

    // Выделяем буфер
    char *data = malloc((size_t)size);

    if (data == NULL) {
        perror("malloc");
        close(file_fd);
        return;
    }

    // Читаем нужный участок файла
    size_t received = 0;

    while (received < (size_t)size) {
        ssize_t n = pread(file_fd, data + received, (size_t)size - received, (off_t)(offset + received)); // чтение файла с заданного смещения

        if (n > 0) {
            received += (size_t)n;
        } else if (n == -1 && errno == EINTR) {
            continue;
        } else {
            free(data);
            close(file_fd);

            send_all(client_fd, "ERR read\n",
                     sizeof("ERR read\n") - 1);
            return;
        }
    }

    close(file_fd);

    // Отправляем заголовок
    char response[64];

    int len = snprintf(response, sizeof(response), "OK %llu\n", size);

    if (len < 0 || (size_t)len >= sizeof(response) || send_all(client_fd, response, (size_t)len) == -1) {
        free(data);
        return;
    }

    // Отправляем содержимое файла
    send_all(client_fd, data, (size_t)size);

    free(data);
}

// Чтение одной строки до '\n'
ssize_t read_line(int fd, char *buffer, size_t max_size)
{
    size_t i = 0;

    while (i < max_size - 1) {
        char c;

        ssize_t n = read(fd, &c, 1);

        if (n == 0) {
            break;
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

int main(void)
{
    // 1. Создаём TCP-сокет
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);

    if (server_fd == -1) {
        perror("socket");
        return EXIT_FAILURE;
    }

    // 2. Разрешаем повторное использование адреса
    int opt = 1;

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) {
        perror("setsockopt");
        close(server_fd);
        return EXIT_FAILURE;
    }

    // 3. Настраиваем адрес сервера
    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));

    addr.sin_family = AF_INET;
    addr.sin_port = htons(PEER_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    // 4. Привязываем сокет к порту
    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("bind");
        close(server_fd);
        return EXIT_FAILURE;
    }

    // 5. Начинаем ожидать подключения
    if (listen(server_fd, BACKLOG) == -1) {
        perror("listen");
        close(server_fd);
        return EXIT_FAILURE;
    }

    printf("Peer listening on port %d\n", PEER_PORT);

    // 6. Принимаем подключения
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len );

        if (client_fd == -1) {
            if (errno == EINTR) {
                continue;
            }

            perror("accept");
            continue;
        }

        char client_ip[INET_ADDRSTRLEN];

        if (inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip)) == NULL) {
            perror("inet_ntop");
            close(client_fd);
            continue;
        }

        printf("Connected peer: %s\n", client_ip);

        // Пока просто читаем запрос и выводим его
        char buffer[MAX_MESSAGE];

        ssize_t n = read_line(client_fd, buffer, sizeof(buffer));

        if (n > 0) {
            char command_buffer[MAX_MESSAGE];
            strcpy(command_buffer, buffer);

            char *saveptr;
            char *cmd = strtok_r(command_buffer, " \t", &saveptr);

            if (cmd != NULL && strcmp(cmd, "PIECE") == 0) {
                handle_piece(client_fd, buffer);
            } else {
                send_all(client_fd, "ERR invalid\n", sizeof("ERR invalid\n") - 1);
            }
        }

        else if (n == 0) {
            printf("Client disconnected\n");
        } else {
            perror("read_line");
        }

        close(client_fd);
    }

    close(server_fd);

    return EXIT_SUCCESS;
}