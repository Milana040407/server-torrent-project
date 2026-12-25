#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ctype.h>

#include <openssl/evp.h> // уже содержит готовую реализацию алгоритма SHA-256.

#define CHUNK_SIZE (16 * 1024)
#define MAX_MESSAGE 1024

#define MAX_PEERS 128
#define HASH_SIZE 65
#define MAX_FILENAME 256

typedef struct {
    char ip[16];
    uint16_t port;
} PeerInfo;

typedef struct {
    unsigned long long size;
    char hash[HASH_SIZE];
    int peer_count;
    PeerInfo peers[MAX_PEERS];
} FileInfo; // Tracker возвращает сразу несколько видов информации. Вместо того чтобы передавать их через множество отдельных аргументов, 
// собираем всё в одну структуру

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

int send_all(int fd, const void *buffer, size_t size)
{
    const char *ptr = buffer;
    size_t sent = 0;

    while (sent < size) {
        ssize_t n = send(fd, ptr + sent, size - sent, MSG_NOSIGNAL);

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
            buffer[i] = '\0';
            return (ssize_t)i;
        }

        buffer[i++] = c;
    }

    buffer[i] = '\0';

    return (ssize_t)i;
}

int recv_all(int fd, void *buffer, size_t size)
{
    char *ptr = buffer;
    size_t received = 0;

    while (received < size) {
        ssize_t n = read(fd, ptr + received, size - received); // для получения указанного количества байтов, а read_line для заголовка

        if (n > 0) {
            received += (size_t)n;
        } else if (n == -1 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }

    return 0;
}

int pwrite_all(int fd, const void *buffer, size_t size, off_t offset)
{
    const char *ptr = buffer;
    size_t written = 0;

    while (written < size) {
        ssize_t n = pwrite(fd, ptr + written, size - written, offset + (off_t)written); // записать данные в файл с определённого смещения.

        if (n > 0) {
            written += (size_t)n;
        } else if (n == -1 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }

    return 0;
}

// Скачивание одного куска
int download_piece(const char *ip, unsigned long port, const char *filename, unsigned long long offset, unsigned long long size, int output_fd)
{
    // Создаём новое TCP-соединение с Seeder: один чанк — одно TCP-соединение
    int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    // - Каждый запрос независим: если скачивание одного чанка завершилось ошибкой, остальные соединения не затрагиваются.
    // - Не нужно придумывать дополнительный протокол для разделения нескольких запросов и ответов внутри одного соединения.
    // - Код проще: установили соединение, обменялись данными, закрыли его.

    if (sock_fd == -1) {
        perror("socket");
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));

    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);

    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        fprintf(stderr, "Invalid IP address\n");
        close(sock_fd);
        return -1;
    }

    if (connect(sock_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("connect");
        close(sock_fd);
        return -1;
    }

    // Формируем запрос PIECE
    char request[MAX_MESSAGE];

    int len = snprintf(request, sizeof(request), "PIECE %s %llu %llu\n", filename, offset, size);

    if (len < 0 || (size_t)len >= sizeof(request)) {
        fprintf(stderr, "Request is too long\n");
        close(sock_fd);
        return -1;
    }

    if (send_all(sock_fd, request, (size_t)len) == -1) {
        perror("send");
        close(sock_fd);
        return -1;
    }

    // Получаем заголовок ответа
    char response[MAX_MESSAGE];

    ssize_t n = read_line(sock_fd, response, sizeof(response));

    if (n <= 0) {
        fprintf(stderr, "Failed to receive response\n");
        close(sock_fd);
        return -1;
    }

    char *saveptr;
    char *status = strtok_r(response, " \t", &saveptr);
    char *size_str = strtok_r(NULL, " \t", &saveptr);
    char *extra = strtok_r(NULL, " \t", &saveptr);

    if (status == NULL || strcmp(status, "OK") != 0 || size_str == NULL || extra != NULL || !is_digits(size_str)) {

        fprintf(stderr, "Seeder returned an error\n");
        close(sock_fd);
        return -1;
    }

    errno = 0;
    char *endptr;

    unsigned long long received_size = strtoull(size_str, &endptr, 10);

    if (errno == ERANGE || *endptr != '\0' ||
        received_size != size) {

        fprintf(stderr, "Unexpected response size\n");
        close(sock_fd);
        return -1;
    }

    // Получаем бинарные данные
    char *data = malloc((size_t)size);

    if (data == NULL) {
        perror("malloc");
        close(sock_fd);
        return -1;
    }

    if (recv_all(sock_fd, data, (size_t)size) == -1) {
        fprintf(stderr, "Failed to receive file data\n");
        free(data);
        close(sock_fd);
        return -1;
    }

    // Записываем кусок в нужное место выходного файла
    if (pwrite_all(output_fd, data, (size_t)size, (off_t)offset) == -1) {
        perror("pwrite");
        free(data);
        close(sock_fd);
        return -1;
    }

    free(data);
    close(sock_fd);

    return 0;
}

// Downloader самостоятельно получает данные (чтобы больше не вводить IP раздающего и размер файла вручную)
int get_file_info(const char *tracker_ip, uint16_t tracker_port, const char *filename, FileInfo *info)
{
    int sockfd = -1;
    struct sockaddr_in tracker_addr;

    char request[MAX_MESSAGE];
    char response[MAX_MESSAGE];

    // Проверяем имя файла.
    if (filename == NULL || info == NULL ||
        strlen(filename) == 0 ||
        strlen(filename) >= MAX_FILENAME) {
        fprintf(stderr, "Invalid filename\n");
        return -1;
    }

    // Создаем TCP-сокет.
    sockfd = socket(AF_INET, SOCK_STREAM, 0);
    // теперь Downloader должен общаться сначала с Tracker, чтобы узнать, кто раздаёт нужный файл, затем с Peer, чтобы непосредственно скачать файл(в download_piece)

    if (sockfd == -1) {
        perror("socket");
        return -1;
    }

    // Настраиваем адрес Tracker.
    memset(&tracker_addr, 0, sizeof(tracker_addr));

    tracker_addr.sin_family = AF_INET;
    tracker_addr.sin_port = htons(tracker_port);

    if (inet_pton(AF_INET, tracker_ip, &tracker_addr.sin_addr) != 1) { // из IPv4(6)-адресом в бинарную структуру в сетевом порядке байтов
        fprintf(stderr, "Invalid Tracker IP\n");
        close(sockfd);
        return -1;
    }

    // Подключаемся к Tracker.
    if (connect(sockfd, (struct sockaddr *)&tracker_addr, sizeof(tracker_addr)) == -1) {
        perror("connect");
        close(sockfd);
        return -1;
    }

    // Формируем GET-запрос.
    int len = snprintf(request, sizeof(request), "GET %s\n", filename);

    if (len < 0 || (size_t)len >= sizeof(request)) {
        fprintf(stderr, "Request is too long\n");
        close(sockfd);
        return -1;
    }

    // Отправляем запрос.
    if (send_all(sockfd, request, (size_t)len) == -1) {
        perror("send");
        close(sockfd);
        return -1;
    }

    // Получаем первую строку ответа.
    if (read_line(sockfd, response, sizeof(response)) <= 0) {
        fprintf(stderr, "Failed to read Tracker response\n");
        close(sockfd);
        return -1;
    }

    // Проверяем, существует ли файл.
    if (strcmp(response, "NOFILE") == 0) {
        fprintf(stderr, "File not found on Tracker\n");
        close(sockfd);
        return -1;
    }

    // Разбираем заголовок FILE <size> <hash> <peer_count>.
    char *saveptr;

    char *cmd = strtok_r(response, " \t", &saveptr);
    char *size_str = strtok_r(NULL, " \t", &saveptr);
    char *hash = strtok_r(NULL, " \t", &saveptr);
    char *count_str = strtok_r(NULL, " \t", &saveptr);
    char *extra = strtok_r(NULL, " \t", &saveptr);

    if (cmd == NULL || size_str == NULL ||
        hash == NULL || count_str == NULL ||
        extra != NULL || strcmp(cmd, "FILE") != 0) {
        fprintf(stderr, "Invalid Tracker response\n");
        close(sockfd);
        return -1;
    }

    // Проверяем числовые поля.
    if (!is_digits(size_str) || !is_digits(count_str)) {
        fprintf(stderr, "Invalid file information\n");
        close(sockfd);
        return -1;
    }

    // Получаем размер файла.
    errno = 0;
    char *endptr;

    unsigned long long file_size = strtoull(size_str, &endptr, 10);

    if (errno != 0 || *endptr != '\0' ||
        file_size > LLONG_MAX) {
        fprintf(stderr, "Invalid file size\n");
        close(sockfd);
        return -1;
    }

    // Проверяем хеш.
    if (strlen(hash) != HASH_SIZE - 1) {
        fprintf(stderr, "Invalid hash\n");
        close(sockfd);
        return -1;
    }

    for (int i = 0; hash[i] != '\0'; i++) {
        if (!isxdigit((unsigned char)hash[i])) { // проверяет, является ли символ 16-ричной цифрой
            fprintf(stderr, "Invalid hash\n");
            close(sockfd);
            return -1;
        }
    }

    // Получаем количество пиров.
    errno = 0;

    unsigned long peer_count = strtoul(count_str, &endptr, 10);

    if (errno != 0 || *endptr != '\0' ||
        peer_count > MAX_PEERS) {
        fprintf(stderr, "Invalid peer count\n");
        close(sockfd);
        return -1;
    }

    // Сохраняем информацию о файле.
    info->size = file_size;
    strcpy(info->hash, hash);
    info->peer_count = (int)peer_count;

    // Читаем информацию о каждом пире.
    for (int i = 0; i < info->peer_count; i++) {

        if (read_line(sockfd, response, sizeof(response)) <= 0) {
            fprintf(stderr, "Failed to read peer information\n");
            close(sockfd);
            return -1;
        }

        char *peer_saveptr;

        char *ip = strtok_r(response, " \t", &peer_saveptr);
        char *port_str = strtok_r(NULL, " \t", &peer_saveptr);
        char *extra_peer = strtok_r(NULL, " \t", &peer_saveptr);

        if (ip == NULL || port_str == NULL || extra_peer != NULL ||
            !is_digits(port_str)) {
            fprintf(stderr, "Invalid peer information\n");
            close(sockfd);
            return -1;
        }

        // Проверяем IPv4-адрес.
        struct in_addr peer_addr;

        if (inet_pton(AF_INET, ip, &peer_addr) != 1) {
            fprintf(stderr, "Invalid peer IP\n");
            close(sockfd);
            return -1;
        }

        // Проверяем порт.
        errno = 0;

        unsigned long peer_port = strtoul(port_str, &endptr, 10);

        if (errno != 0 || *endptr != '\0' ||
            peer_port == 0 || peer_port > 65535) {
            fprintf(stderr, "Invalid peer port\n");
            close(sockfd);
            return -1;
        }

        // Сохраняем информацию о пире.
        strcpy(info->peers[i].ip, ip);
        info->peers[i].port = (uint16_t)peer_port;
    }

    close(sockfd);

    return 0;
}

/*Самое главное здесь — три операции OpenSSL:
- EVP_DigestInit_ex() — инициализирует вычисление хеша.
- EVP_DigestUpdate() — добавляет очередную порцию данных в вычисление.
- EVP_DigestFinal_ex() — завершает вычисление и возвращает результат. */
int calculate_sha256(const char *filename, char hash[HASH_SIZE])
{
    FILE *file = fopen(filename, "rb");

    if (file == NULL) {
        perror("fopen");
        return -1;
    }

    EVP_MD_CTX *ctx = EVP_MD_CTX_new(); // функция создаёт и выделяет память под структуру OpenSSL — контекст вычисления хеша, а ctx — это объект, 
    // в котором OpenSSL хранит промежуточное состояние вычисления

    if (ctx == NULL) {
        fprintf(stderr, "Failed to create hash context\n");
        fclose(file);
        return -1;
    }

    if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1) {
        fprintf(stderr, "Failed to initialize SHA-256\n");
        EVP_MD_CTX_free(ctx);
        fclose(file);
        return -1;
    }

    unsigned char buffer[CHUNK_SIZE];
    size_t bytes_read;

    while ((bytes_read = fread(buffer, 1, sizeof(buffer), file)) > 0) {
    // файл может быть очень большим. Нам необязательно загружать его целиком в оперативную память: читаем небольшими блоками и постепенно передаём 
    // их алгоритму SHA-256.
        if (EVP_DigestUpdate(ctx, buffer, bytes_read) != 1) {
            fprintf(stderr, "Failed to update SHA-256\n");
            EVP_MD_CTX_free(ctx);
            fclose(file);
            return -1;
        }
    }

    if (ferror(file)) {
        perror("fread");
        EVP_MD_CTX_free(ctx);
        fclose(file);
        return -1;
    }

    unsigned char digest[EVP_MAX_MD_SIZE]; // записывает сюда результат
    unsigned int digest_len; // записывает сюда длину результата

    if (EVP_DigestFinal_ex(ctx, digest, &digest_len) != 1 ||
        digest_len != 32) { // Для SHA-256 результат всегда составляет 32 байта
        fprintf(stderr, "Failed to finalize SHA-256\n");
        EVP_MD_CTX_free(ctx);
        fclose(file);
        return -1;
    }

    EVP_MD_CTX_free(ctx);
    fclose(file);

    // Преобразуем 32 байта хеша в 64 шестнадцатеричных символа.
    for (unsigned int i = 0; i < digest_len; i++) {
        snprintf(hash + i * 2, 3, "%02x", digest[i]);
    }

    hash[64] = '\0';

    return 0;
}

int main(int argc, char *argv[])
{
    if (argc != 6 || strcmp(argv[1], "download") != 0) {
        fprintf(stderr, "Usage: %s download TRACKER_IP TRACKER_PORT " "REMOTE_FILE OUTPUT\n", argv[0]);
        return 1;
    }

    // Проверяем порт Tracker.
    if (!is_digits(argv[3])) {
        fprintf(stderr, "Invalid Tracker port\n");
        return 1;
    }

    errno = 0;
    char *endptr;

    unsigned long tracker_port = strtoul(argv[3], &endptr, 10); // изначально мы получаем не как числа, а как текстовые строки

    if (errno != 0 || *endptr != '\0' || tracker_port == 0 || tracker_port > 65535) {
        fprintf(stderr, "Invalid Tracker port\n");
        return 1;
    }

    // Получаем информацию о файле от Tracker.
    FileInfo info;

    if (get_file_info(argv[2], (uint16_t)tracker_port, argv[4], &info) == -1) {
        return 1;
    }

    printf("File size: %llu bytes\n", info.size);
    printf("Hash: %s\n", info.hash);
    printf("Peers: %d\n", info.peer_count);

    // Проверяем, есть ли пиры, у которых можно скачать файл.
    if (info.size > 0 && info.peer_count == 0) {
        fprintf(stderr, "No peers available\n");
        return 1;
    }

    // Создаём выходной файл
    int output_fd = open(argv[5], O_CREAT | O_RDWR | O_TRUNC, 0644);

    if (output_fd == -1) {
        perror("open");
        return 1;
    }

    // Сразу задаём полный размер выходного файла
    if (ftruncate(output_fd, (off_t)info.size) == -1) {
        perror("ftruncate");
        close(output_fd);
        return 1;
    }

    // Вычисляем количество кусков
    unsigned long long chunk_count = info.size / CHUNK_SIZE + (info.size % CHUNK_SIZE != 0); // последнее возвращает 1, если остаток есть; 0, если остатка нет

    printf("Downloading %llu chunks...\n", chunk_count);

    // Пока используем только первого пира из списка.
    const char *peer_ip = info.peers[0].ip;
    uint16_t peer_port = info.peers[0].port;

    // Скачиваем файл по частям
    for (unsigned long long i = 0; i < chunk_count; i++) {

        unsigned long long offset = i * CHUNK_SIZE;
        unsigned long long size = CHUNK_SIZE;

        // Последний кусок может быть короче
        if (size > info.size - offset) { // гарантирует, что скачаем чанк целиком, но не попытаемся прочитать больше байтов, чем осталось в файле
            size = info.size - offset;
        }

        printf("Downloading chunk %llu/%llu\n", i + 1, chunk_count);

        if (download_piece(peer_ip, peer_port, argv[4], offset, size, output_fd) == -1) {
            fprintf(stderr, "Failed to download chunk %llu\n", i);
            close(output_fd);
            return 1;
        }
    }

    close(output_fd);

    // Вычисляем SHA-256 скачанного файла.
    char calculated_hash[HASH_SIZE];

    if (calculate_sha256(argv[5], calculated_hash) == -1) {
        unlink(argv[5]);
        return 1;
    }

    printf("Calculated hash: %s\n", calculated_hash);

    // Сравниваем с хешем, полученным от Tracker.
    if (strcmp(calculated_hash, info.hash) != 0) {
        fprintf(stderr, "SHA-256 mismatch! File is corrupted.\n");
        unlink(argv[5]);
        return 1;
    }

    printf("SHA-256 verification successful!\n");
    printf("Download completed!\n");

    return 0;
}

/* Например, вызов:
FileInfo info;

if (get_file_info("127.0.0.1", 9000, "test.txt", &info) == -1) {
    return 1;
}

означает:
- подключиться к Tracker по адресу 127.0.0.1:9000;
- запросить информацию о test.txt;
- записать полученные данные в info.
После этого можно обращаться к ним */