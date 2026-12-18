#include <fcntl.h>
#include <csignal>

#include <iostream>
#include <chrono>
#include <thread>
#include <algorithm>

#include "strict_conversions.hh"
#include "socket.hh"
#include "file_descriptor.hh"
#include "exception.hh"
#include "filesystem.hh"
#include "file_message.hh"
#include "util.hh"

using namespace std;
using namespace std::chrono;

/* Keep retrying for this long before giving up. A transient network outage
 * (e.g., a NIC link flap that makes systemd-networkd drop the DHCP address for
 * ~10 seconds) or a restart of the receiver must not fail the file transfer,
 * because a failed transfer takes down the entire transcoding pipeline. */
static constexpr auto max_retry_duration = seconds(60);
static constexpr auto initial_backoff = milliseconds(100);
static constexpr auto max_backoff = seconds(4);

/* a single connection attempt or transfer that makes no progress for this
 * long is aborted and retried */
static constexpr unsigned int attempt_timeout_ms = 10000;

void print_usage(const string & program_name)
{
  cerr <<
  "Usage: " << program_name << " SRC-PATH HOST PORT DST-DIR\n\n"
  "Transfer the file at SRC-PATH to DST-DIR on HOST:PORT"
  << endl;
}

/* deliver the file (fd) to dst_path on dst_addr; throw on any failure */
void send_file(FileDescriptor & fd, const Address & dst_addr,
               const string & dst_path)
{
  TCPSocket socket;
  socket.set_timeout(attempt_timeout_ms);

  /* The receiver saves whatever it has received once the connection is
   * closed gracefully. So unless the delivery below is confirmed, closing the
   * socket must reset the connection instead -- whether on an error or when
   * this process gets killed mid-transfer (e.g., by a pipeline teardown) --
   * so that the receiver discards the partial file instead of saving it. */
  socket.set_abortive_close();

  socket.connect(dst_addr);
  cerr << "Connected to " << socket.peer_address().str() << endl;

  /* send dst_path first */
  FileMsg metadata(dst_path.size(), dst_path);
  socket.write(metadata.to_string());

  /* send the file at src_path (from the beginning in case of a retry) */
  fd.seek(0, SEEK_SET);
  for (;;) {
    const string data = fd.read();
    if (data.empty()) {  // EOF
      break;
    }

    socket.write(data);
  }

  /* signal the end of file (FIN), then wait for the receiver to close the
   * connection, which it does only after receiving the entire file; closing
   * the socket after that point no longer resets anything */
  socket.shutdown_write();
  while (not socket.read().empty()) {}
}

int main(int argc, char * argv[])
{
  if (argc < 1) {
    abort();
  }

  if (argc != 5) {
    print_usage(argv[0]);
    return EXIT_FAILURE;
  }

  /* report a reset connection as an error (EPIPE) instead of being killed */
  if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    throw runtime_error("signal: failed to ignore SIGPIPE");
  }

  string src_path = argv[1];
  string dst_ip = argv[2];
  uint16_t dst_port = narrow_cast<uint16_t>(stoi(argv[3]));
  string dst_dir = argv[4];

  const Address dst_addr {dst_ip, dst_port};
  const string dst_path = fs::path(dst_dir) / fs::path(src_path).filename();

  /* open the file before connecting: the open file stays readable during
   * retries even if the file is removed (e.g., by windowcleaner) meanwhile */
  FileDescriptor fd(CheckSystemCall("open (" + src_path + ")",
                    open(src_path.c_str(), O_RDONLY)));

  const auto deadline = steady_clock::now() + max_retry_duration;
  milliseconds backoff = initial_backoff;

  for (unsigned int attempt = 1; ; attempt++) {
    try {
      send_file(fd, dst_addr, dst_path);
      break;
    } catch (const exception & e) {
      cerr << "[" << date_time() << "] Warning: attempt " << attempt
           << " to deliver " << src_path << " to " << dst_addr.str()
           << " failed: " << e.what() << endl;

      if (steady_clock::now() + backoff > deadline) {
        cerr << "[" << date_time() << "] Error: giving up on delivering "
             << src_path << " after " << attempt << " attempts" << endl;
        return EXIT_FAILURE;
      }

      this_thread::sleep_for(backoff);
      backoff = min(backoff * 2, duration_cast<milliseconds>(max_backoff));
    }
  }

  fd.close();

  cerr << "Delivered file " << src_path << endl;

  return EXIT_SUCCESS;
}
