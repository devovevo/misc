#include "common.h"
#include <string.h>

int main() {
  int sock_fd = socket(AF_INET, SOCK_STREAM, 0);

  struct sockaddr_in address = server_addr();
  inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);

  int err = connect(sock_fd, (struct sockaddr *)&address, sizeof(address));
  if (err) {
    printf("Error connecting: %s", strerror(err));
    return err;
  }

  send(sock_fd, "Hello from client", 17, 0);
  char buffer[1024] = {0};
  read(sock_fd, buffer, sizeof(buffer));

  printf("%s\n", buffer);

  close(sock_fd);
  return 0;
}
