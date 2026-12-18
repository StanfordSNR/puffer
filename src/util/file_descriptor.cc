/* -*-mode:c++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */

#include "file_descriptor.hh"
#include "exception.hh"

#include <unistd.h>
#include <fcntl.h>
#include <cassert>
#include <sys/file.h>

using namespace std;

/* construct from fd number */
FileDescriptor::FileDescriptor( const int fd )
  : fd_( fd ),
   eof_( false ),
   read_count_( 0 ),
   write_count_( 0 )
{
  /* set close-on-exec flag so our file descriptors
    aren't passed on to unrelated children (like a shell) */
  CheckSystemCall( "fcntl FD_CLOEXEC", fcntl( fd_, F_SETFD, FD_CLOEXEC ) );
}

/* move constructor */
FileDescriptor::FileDescriptor( FileDescriptor && other )
  : fd_( other.fd_ ),
   eof_( other.eof_ ),
   read_count_( other.read_count_ ),
   write_count_( other.write_count_ )
{
  /* mark other file descriptor as inactive */
  other.fd_ = -1;
}

/* move assignment */
FileDescriptor & FileDescriptor::operator=(FileDescriptor && other)
{
  fd_ = other.fd_;
  eof_ = other.eof_;
  read_count_ = other.read_count_;
  write_count_ = other.write_count_;

  /* mark other file descriptor as inactive */
  other.fd_ = -1;

  return *this;
}

/* close method throws exception on failure */
void FileDescriptor::close()
{
  if ( fd_ < 0 ) { /* has already been moved away or closed */
    return;
  }

  CheckSystemCall( "close", ::close( fd_ ) );

  fd_ = -1;
}

/* destructor tries to close, but catches exception */
FileDescriptor::~FileDescriptor()
{
  try {
    close();
  } catch ( const exception & e ) { /* don't throw from destructor */
    print_exception( "FileDescriptor", e );
  }
}

/* attempt to write a portion of a string */
string_view::const_iterator FileDescriptor::write( const string_view::const_iterator begin,
                                                   const string_view::const_iterator end )
{
  if ( begin >= end ) {
    throw runtime_error( "nothing to write" );
  }

  ssize_t bytes_written = ::write( fd_, &*begin, end - begin );

  if ( bytes_written <= 0 ) {
    if (bytes_written == -1 and errno == EWOULDBLOCK) {
      return begin;
    } else if (bytes_written == -1) {
      throw unix_error( "FileDescriptor::write()" );
    } else {
      throw runtime_error( "FileDescriptor::write(): wrote 0 bytes" );
    }
  }

  register_write();

  return begin + bytes_written;
}

/* read method */
string FileDescriptor::read( const size_t limit )
{
  char buffer[ BUFFER_SIZE ];

  ssize_t bytes_read = CheckSystemCall( "read", ::read( fd_, buffer, min( BUFFER_SIZE, limit ) ) );
  if ( bytes_read == 0 ) {
    set_eof();
  }

  register_read();

  return string( buffer, bytes_read );
}

/* write method */
string_view::const_iterator FileDescriptor::write( const string_view buffer )
{
  auto it = buffer.begin();

  while (it != buffer.end()) {
    auto new_it = write(it, buffer.end());

    if (new_it == it) { // EWOULDBLOCK
      throw runtime_error("cannot write all");
    }

    it = new_it;
  }

  return it;
}

size_t FileDescriptor::nb_write( const string_view buffer )
{
  if (buffer.empty()) {
    throw runtime_error("attempted to write empty data");
  }

  const ssize_t bytes_written = ::write(fd_, buffer.data(), buffer.size());

  if (bytes_written <= 0) {
    if (bytes_written == -1 and errno == EWOULDBLOCK) {
      return 0; // return 0 to indicate EWOULDBLOCK
    }

    throw unix_error("FileDescriptor::nb_write()");
  }

  register_write();

  return bytes_written;
}

string FileDescriptor::read_exactly( const size_t length,
                                     const bool fail_silently )
  {
    std::string ret;

    while ( ret.size() < length ) {
      ret.append( read( length - ret.size() ) );
      if ( eof() ) {
        if ( fail_silently ) {
          return ret;
        }
        else {
          throw std::runtime_error( "read_exactly: reached EOF before reaching target" );
        }
      }
    }

    assert( ret.size() == length );
    return ret;
  }

void FileDescriptor::acquire_exclusive_flock()
{
  CheckSystemCall( "flock", flock( fd_num(), LOCK_EX ) );
}

void FileDescriptor::acquire_shared_flock()
{
  CheckSystemCall( "flock", flock( fd_num(), LOCK_SH ) );
}

void FileDescriptor::release_flock()
{
  CheckSystemCall( "flock", flock( fd_num(), LOCK_UN ) );
}

void FileDescriptor::set_blocking( const bool block )
{
  int flags = CheckSystemCall( "fcntl F_GETFL", fcntl( fd_, F_GETFL ) );

  if ( block ) {
    flags = flags & ~O_NONBLOCK;
  } else {
    flags = flags | O_NONBLOCK;
  }

  CheckSystemCall( "fcntl F_SETFL", fcntl( fd_, F_SETFL, flags ) );
}

uint64_t FileDescriptor::seek(const int64_t offset, const int whence)
{
  return CheckSystemCall("lseek", lseek(fd_num(), offset, whence));
}

uint64_t FileDescriptor::curr_offset()
{
  return seek(0, SEEK_CUR);
}

uint64_t FileDescriptor::inc_offset(const int64_t offset)
{
  return seek(offset, SEEK_CUR);
}

void FileDescriptor::reset_offset()
{
  seek(0, SEEK_SET);
  set_eof(false);
}

uint64_t FileDescriptor::filesize()
{
  uint64_t prev_offset = curr_offset();
  uint64_t fsize = seek(0, SEEK_END);

  /* seek back to the previous offset */
  seek(prev_offset, SEEK_SET);

  return fsize;
}
