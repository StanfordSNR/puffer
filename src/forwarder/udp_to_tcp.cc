#include <unistd.h>
#include <sys/prctl.h>

#include <iostream>
#include <string>
#include <cstdint>
#include <deque>
#include <csignal>

#include "exception.hh"
#include "strict_conversions.hh"
#include "socket.hh"
#include "poller.hh"
#include "util.hh"

using namespace std;
using namespace PollerShortNames;

/* drop a TCP client that leaves more than this much data undrained */
static constexpr uint64_t max_buffer_size = 50 * 1024 * 1024; // 50 MB

void print_usage(const string & program_name)
{
  cerr <<
  "Usage: " << program_name << " UDP-PORT TCP-PORT\n\n"
  "Listen on the TCP port and accept the first connection only. Then start\n"
  "forwarding datagrams from the UDP port to the connected TCP socket.\n"
  "If the client disconnects or fails, accept the next connection."
  << endl;
}

/* Forward datagrams to the next client that connects, and return when the
 * client disconnects, fails, or falls too far behind. Client errors must not
 * terminate the forwarder: otherwise the decoder can no longer reconnect
 * until someone restarts the forwarder by hand. */
void accept_one_client(TCPSocket & listening_socket, const uint16_t udp_port)
{
  Poller poller;

  /* create a UDP socket */
  UDPSocket udp_socket;
  udp_socket.bind(Address("0", udp_port));
  udp_socket.set_blocking(false);

  /* wait for the first connection blockingly; get the peer address from
   * accept(), since getpeername() fails if the client is already gone */
  Address peer_addr;
  TCPSocket client = listening_socket.accept(peer_addr);
  client.set_blocking(false);

  cerr << "[" << date_time() << "] Start forwarding datagrams from UDP "
       << udp_socket.local_address().str() << " to TCP "
       << peer_addr.str() << endl;

  /* start forwarding */
  deque<string> buffer;
  uint64_t buffer_size = 0;
  bool client_dropped = false;

  /* reset (rather than gracefully close) the connection to a failed client,
   * so that the client notices right away instead of waiting for stale data */
  const auto drop_client = [&](const string & reason) {
    if (not client_dropped) {
      client_dropped = true;
      cerr << "[" << date_time() << "] Error: dropping TCP client "
           << peer_addr.str() << ": " << reason << endl;

      try {
        client.set_abortive_close();
      } catch (const exception & e) {
        cerr << "Warning: " << e.what() << endl;
      }
    }

    return ResultType::Exit;
  };

  /* read datagrams from UDP socket into the buffer */
  poller.add_action(Poller::Action(udp_socket, Direction::In,
    [&]() {
      while (true) {
        const auto [ignore, data] = udp_socket.recvfrom();

        if (not data) { // EWOULDBLOCK; try again when data is available
          break;
        }

        buffer_size += data->size();

        buffer.emplace_back(move(*data));

        if (buffer_size > max_buffer_size) {
          return drop_client("buffered " + to_string(buffer_size)
                             + " bytes that the client has not drained");
        }
      }

      return ResultType::Continue;
    }
  ));

  /* write datagrams to TCP client socket from the buffer */
  poller.add_action(Poller::Action(client, Direction::Out,
    [&]() {
      try {
        while (not buffer.empty()) {
          string & data = buffer.front();

          const size_t bytes_written = client.nb_write(data);
          if (bytes_written == 0) { // EWOULDBLOCK
            break;
          }

          buffer_size -= bytes_written;

          if (bytes_written < data.size()) { // partial write
            data.erase(0, bytes_written);
          } else { // full write
            buffer.pop_front();
          }
        }
      } catch (const exception & e) { // e.g., connection reset by peer
        return drop_client(e.what());
      }

      return ResultType::Continue;
    },
    /* interested only when buffer is not empty */
    [&buffer]() {
      return not buffer.empty();
    },
    /* POLLERR or POLLHUP */
    [&]() { drop_client("socket error or hangup"); }
  ));

  /* check if TCP client socket has closed */
  poller.add_action(Poller::Action(client, Direction::In,
    [&]() {
      string data;
      try {
        data = client.read();
      } catch (const exception & e) {
        return drop_client(e.what());
      }

      if (data.empty()) {
        cerr << "[" << date_time() << "] Error: TCP client "
             << peer_addr.str() << " has closed the connection" << endl;
        return ResultType::Exit;
      } else {
        cerr << "Warning: ignoring data received from TCP client" << endl;
      }

      return ResultType::Continue;
    },
    [] { return true; },
    /* POLLERR or POLLHUP */
    [&]() { drop_client("socket error or hangup"); }
  ));

  for (;;) {
    auto ret = poller.poll(-1);
    if (ret.result != Poller::Result::Type::Success or client_dropped) {
      return;
    }
  }
}

int main(int argc, char * argv[])
{
  if (argc < 1) {
    abort();
  }

  if (argc != 3) {
    print_usage(argv[0]);
    return EXIT_FAILURE;
  }

  /* a write to a reset connection must fail with EPIPE (and drop the client)
   * instead of killing the forwarder silently with SIGPIPE */
  if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    throw runtime_error("signal: failed to ignore SIGPIPE");
  }

  /* exit with the parent: an orphan would wait in accept() forever, holding
   * the UDP and TCP ports so that the channel cannot be restarted */
  if (prctl(PR_SET_PDEATHSIG, SIGTERM) == -1) {
    throw unix_error("prctl: failed to set parent-death signal");
  }

  /* the parent may have exited before the prctl() above ran */
  if (getppid() == 1) {
    cerr << "Error: parent process has already exited" << endl;
    return EXIT_FAILURE;
  }

  uint16_t udp_port = narrow_cast<uint16_t>(stoi(argv[1]));
  uint16_t tcp_port = narrow_cast<uint16_t>(stoi(argv[2]));

  /* create a TCP socket */
  TCPSocket listening_socket;
  listening_socket.set_reuseaddr();
  listening_socket.bind(Address("0", tcp_port));
  listening_socket.listen();
  cerr << "Listening on TCP " << listening_socket.local_address().str() << endl;

  for (;;) {
    accept_one_client(listening_socket, udp_port);
    cerr << "[" << date_time() << "] Error recovery: waiting to accept "
         << "a new TCP connection" << endl;
  }

  return EXIT_SUCCESS;
}
