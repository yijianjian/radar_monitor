#ifndef RADAR_CONN_H
#define RADAR_CONN_H

/* Send a JSON-RPC request to a radar and receive the response.
 * Each call opens a new TCP connection, sends the request, reads the response,
 * and closes the connection.
 *
 * Returns 0 on success (response allocated in *response_out, caller must free),
 * or -1 on error. */
int radar_send_command(const char* ip, int port, const char* request, char** response_out);

#endif /* RADAR_CONN_H */
