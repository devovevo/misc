#include "common.h"
#include <string.h>

int main() {
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);

  struct sockaddr_in address = server_addr();
  int err = bind(server_fd, (struct sockaddr *)&address, sizeof(address));
  if (err) {
    printf("Socket bind failed with: %s", strerror(err));
    return err;
  }

  listen(server_fd, 3);
  int client_socket = accept(server_fd, NULL, NULL);

  char buffer[1024] = {0};
  read(client_socket, buffer, sizeof(buffer));
  send(client_socket, "Hello from server", 17, 0);

  printf("%s\n", buffer);

  close(client_socket);
  close(server_fd);
  return 0;
}
