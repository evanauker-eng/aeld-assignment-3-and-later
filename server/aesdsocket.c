#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <syslog.h>
#include <unistd.h>

#define PORT 9000
#define DATA_FILE "/var/tmp/aesdsocketdata"
#define RECV_SIZE 1024

static volatile sig_atomic_t exit_requested = 0;

static void signal_handler(int signal_number){
    (void)signal_number;
    exit_requested = 1;
}

static int install_signal_handlers(void){
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = signal_handler;
    sigemptyset(&action.sa_mask);

    if (sigaction(SIGINT, &action, NULL) == -1)
        return -1;

    if (sigaction(SIGTERM, &action, NULL) == -1)
        return -1;

    signal(SIGPIPE, SIG_IGN);
    return 0;
}

static int write_all(int fd, const char *buffer, size_t length){
    size_t written = 0;

    while (written < length) {
        ssize_t result = write(fd, buffer + written, length - written);

        if (result == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }

        if (result == 0)
            return -1;
        written += (size_t)result;
    }

    return 0;
}

static int send_file(int client_fd){
    char buffer[RECV_SIZE];
    int file_fd = open(DATA_FILE, O_RDONLY);

    if (file_fd == -1) {
        syslog(LOG_ERR, "Unable to open data file: %s", strerror(errno));
        return -1;
    }

    while (1) {
        ssize_t bytes_read = read(file_fd, buffer, sizeof(buffer));

        if (bytes_read == 0)
            break;

        if (bytes_read == -1) {
            if (errno == EINTR)
                continue;

            syslog(LOG_ERR, "Error reading data file: %s", strerror(errno));
            close(file_fd);
            return -1;
        }

        size_t sent = 0;

        while (sent < (size_t)bytes_read) {
            ssize_t result = send(client_fd, buffer + sent,
                                  (size_t)bytes_read - sent, MSG_NOSIGNAL);

            if (result == -1) {
                if (errno == EINTR)
                    continue;

                close(file_fd);
                return -1;
            }

            if (result == 0) {
                close(file_fd);
                return -1;
            }

            sent += (size_t)result;
        }
    }

    close(file_fd);
    return 0;
}

static int append_packet(const char *packet, size_t length){
    int file_fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (file_fd == -1) {
        syslog(LOG_ERR, "Unable to open data file: %s", strerror(errno));
        return -1;
    }

    int result = write_all(file_fd, packet, length);

    if (close(file_fd) == -1)
        result = -1;

    return result;
}

static int handle_client(int client_fd){
    char recv_buffer[RECV_SIZE];
    char *packet = NULL;
    size_t packet_length = 0;
    size_t packet_capacity = 0;
    int result = 0;

    while (!exit_requested) {
        ssize_t bytes_received = recv(client_fd, recv_buffer,
                                      sizeof(recv_buffer), 0);

        if (bytes_received == 0)
            break;

        if (bytes_received == -1) {
            if (errno == EINTR) {
                if (exit_requested)
                    break;
                continue;
            }

            syslog(LOG_ERR, "Error receiving data: %s", strerror(errno));
            result = -1;
            break;
        }

        for (ssize_t i = 0; i < bytes_received; i++) {
            if (packet_length == packet_capacity) {
                size_t new_capacity = packet_capacity ? packet_capacity * 2 : RECV_SIZE;

                char *new_packet = realloc(packet, new_capacity);

                if (new_packet == NULL) {
                    syslog(LOG_ERR, "Unable to allocate packet buffer");
                    result = -1;
                    goto cleanup;
                }

                packet = new_packet;
                packet_capacity = new_capacity;
            }

            packet[packet_length++] = recv_buffer[i];

            if (recv_buffer[i] == '\n') {
                if (append_packet(packet, packet_length) == -1) {
                    syslog(LOG_ERR, "Unable to append packet");
                    result = -1;
                    goto cleanup;
                }

                if (send_file(client_fd) == -1) {
                    syslog(LOG_ERR, "Unable to send data file to client");
                    result = -1;
                    goto cleanup;
                }

                packet_length = 0;
            }
        }
    }

cleanup:
    free(packet);
    return result;
}

static int create_server_socket(void){
    int server_fd;
    int option = 1;
    struct sockaddr_in server_address;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);

    if (server_fd == -1) {
        syslog(LOG_ERR, "Socket creation failed: %s", strerror(errno));
        return -1;
    }

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR,
                   &option, sizeof(option)) == -1) {
        syslog(LOG_ERR, "setsockopt failed: %s", strerror(errno));
        close(server_fd);
        return -1;
    }

    memset(&server_address, 0, sizeof(server_address));
    server_address.sin_family = AF_INET;
    server_address.sin_addr.s_addr = htonl(INADDR_ANY);
    server_address.sin_port = htons(PORT);

    if (bind(server_fd, (struct sockaddr *)&server_address,
             sizeof(server_address)) == -1) {
        syslog(LOG_ERR, "Bind failed: %s", strerror(errno));
        close(server_fd);
        return -1;
    }

    return server_fd;
}

static int daemonize(void){
    pid_t pid = fork();

    if (pid == -1) {
        syslog(LOG_ERR, "Fork failed: %s", strerror(errno));
        return -1;
    }

    if (pid > 0)
        return 1;

    if (setsid() == -1) {
        syslog(LOG_ERR, "setsid failed: %s", strerror(errno));
        return -1;
    }

    int null_fd = open("/dev/null", O_RDWR);

    if (null_fd == -1)
        return -1;

    if (dup2(null_fd, STDIN_FILENO) == -1 ||
        dup2(null_fd, STDOUT_FILENO) == -1 ||
        dup2(null_fd, STDERR_FILENO) == -1) {
        close(null_fd);
        return -1;
    }

    if (null_fd > STDERR_FILENO)
        close(null_fd);

    return 0;
}

int main(int argc, char *argv[]){
    bool daemon_mode = false;
    int option;

    while ((option = getopt(argc, argv, "d")) != -1) {
        if (option == 'd')
            daemon_mode = true;
        else
            return -1;
    }

    openlog("aesdsocket", LOG_PID, LOG_USER);

    if (install_signal_handlers() == -1) {
        syslog(LOG_ERR, "Unable to install signal handlers");
        closelog();
        return -1;
    }

    int server_fd = create_server_socket();

    if (server_fd == -1) {
        closelog();
        return -1;
    }

    if (daemon_mode) {
        int daemon_result = daemonize();

        if (daemon_result == -1) {
            close(server_fd);
            closelog();
            return -1;
        }

        if (daemon_result == 1) {
            close(server_fd);
            closelog();
            return 0;
        }
    }

    if (listen(server_fd, 10) == -1) {
        syslog(LOG_ERR, "Listen failed: %s", strerror(errno));
        close(server_fd);
        unlink(DATA_FILE);
        closelog();
        return -1;
    }

    while (!exit_requested) {
        struct sockaddr_in client_address;
        socklen_t client_length = sizeof(client_address);

        int client_fd = accept(server_fd,
                               (struct sockaddr *)&client_address,
                               &client_length);

        if (client_fd == -1) {
            if (errno == EINTR && exit_requested)
                break;

            if (errno == EINTR)
                continue;

            syslog(LOG_ERR, "Accept failed: %s", strerror(errno));
            break;
        }

        char client_ip[INET_ADDRSTRLEN];

        if (inet_ntop(AF_INET, &client_address.sin_addr,
                      client_ip, sizeof(client_ip)) == NULL) {
            strcpy(client_ip, "unknown");
        }

        syslog(LOG_INFO, "Accepted connection from %s", client_ip);

        handle_client(client_fd);

        close(client_fd);
        syslog(LOG_INFO, "Closed connection from %s", client_ip);
    }

    syslog(LOG_INFO, "Caught signal, exiting");

    close(server_fd);
    unlink(DATA_FILE);
    closelog();

    return 0;
}
