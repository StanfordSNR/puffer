/* -*-mode:c++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */

#include "captions.hh"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <iostream>

#include "exception.hh"
#include "file_descriptor.hh"
#include "filesystem.hh"
#include "json.hpp"

using namespace std;
using json = nlohmann::json;

/* roll-up captions arrive two characters at a time; update them this often */
static const uint64_t min_update_interval = 90000 / 10;

/* erase captions if the service goes silent (47 CFR 15.119 suggests 16 s) */
static const uint64_t silence_timeout = 16 * 90000;

/* CEA-608 is mostly ASCII, with these exceptions */
static char16_t basic_character( const uint8_t c )
{
  switch ( c ) {
  case 0x27: return u'’';
  case 0x2a: return u'á';
  case 0x5c: return u'é';
  case 0x5e: return u'í';
  case 0x5f: return u'ó';
  case 0x60: return u'ú';
  case 0x7b: return u'ç';
  case 0x7c: return u'÷';
  case 0x7d: return u'Ñ';
  case 0x7e: return u'ñ';
  case 0x7f: return u'█';
  default: return c;
  }
}

/* second byte 0x30 to 0x3f */
static const char16_t special_characters[] = u"®°½¿™¢£♪à\u00a0èâêîôû";

/* second byte 0x20 to 0x3f */
static const char16_t extended_spanish_french[] =
  u"ÁÉÓÚÜü‘¡*'—©℠•“”ÀÂÇÈÊËëÎÏïÔÙùÛ«»";
static const char16_t extended_portuguese_german[] =
  u"ÃãÍÌìÒòÕõ{}\\^_|~ÄäÖöß¥¤¦ÅåØø┌┐└┘";

static_assert( sizeof( special_characters ) == 17 * sizeof( char16_t ), "" );
static_assert( sizeof( extended_spanish_french ) == 33 * sizeof( char16_t ), "" );
static_assert( sizeof( extended_portuguese_german ) == 33 * sizeof( char16_t ), "" );

static void append_utf8( string & out, const char16_t c )
{
  if ( c < 0x80 ) {
    out += static_cast<char>( c );
  } else if ( c < 0x800 ) {
    out += static_cast<char>( 0xc0 | (c >> 6) );
    out += static_cast<char>( 0x80 | (c & 0x3f) );
  } else {
    out += static_cast<char>( 0xe0 | (c >> 12) );
    out += static_cast<char>( 0x80 | ((c >> 6) & 0x3f) );
    out += static_cast<char>( 0x80 | (c & 0x3f) );
  }
}

static bool odd_parity( const uint8_t byte )
{
  return __builtin_parity( byte );
}

string extract_cc_data( const string_view & video_data )
{
  static const string_view start_code_prefix { "\0\0\1", 3 };
  static const string_view cc_identifier { "GA94\3", 5 };
  static const uint8_t user_data_start_code = 0xb2;
  static const uint8_t first_slice = 0x01, last_slice = 0xaf;

  string cc_data;

  size_t position = 0;
  while ( (position = video_data.find( start_code_prefix, position ))
          != string_view::npos ) {
    position += start_code_prefix.size();
    if ( position >= video_data.size() ) {
      break;
    }

    const uint8_t start_code = video_data[ position++ ];
    if ( start_code >= first_slice and start_code <= last_slice ) {
      break; /* user data precedes the slices */
    }

    if ( start_code != user_data_start_code
         or video_data.substr( position, cc_identifier.size() ) != cc_identifier ) {
      continue;
    }

    /* flags and cc_count (1 byte), em_data (1 byte), and the constructs */
    const string_view payload = video_data.substr( position + cc_identifier.size() );
    if ( payload.size() < 2 or not ( payload[ 0 ] & 0x40 ) ) {
      continue;
    }

    const size_t length = 3 * ( payload[ 0 ] & 0x1f );
    if ( payload.size() >= 2 + length ) {
      cc_data.append( payload.data() + 2, length );
    }
  }

  return cc_data;
}

bool CaptionDecoder::decode( const uint8_t first_with_parity,
                             const uint8_t second_with_parity )
{
  const uint8_t first = first_with_parity & 0x7f;
  const uint8_t second = second_with_parity & 0x7f;

  if ( first == 0 and second == 0 ) {
    last_control_ = 0;
    return false;
  }

  if ( not odd_parity( first_with_parity ) ) {
    return false;
  }

  if ( first >= 0x10 and first < 0x20 ) {
    if ( second < 0x20 or not odd_parity( second_with_parity ) ) {
      return false;
    }

    /* control codes are sent twice in a row for robustness; obey only one */
    const uint16_t code = (first << 8) | second;
    if ( code == last_control_ ) {
      last_control_ = 0;
      return channel_1_;
    }
    last_control_ = code;

    channel_1_ = not ( first & 0x08 );
    if ( channel_1_ ) {
      control( first, second );
    }
    return channel_1_;
  }

  last_control_ = 0;

  if ( first < 0x20 or not channel_1_ ) {
    return false;
  }

  put( basic_character( first ) );
  if ( second >= 0x20 and odd_parity( second_with_parity ) ) {
    put( basic_character( second ) );
  }
  return true;
}

void CaptionDecoder::control( const uint8_t first, const uint8_t second )
{
  if ( second >= 0x40 ) {
    preamble( first, second );
  } else if ( first == 0x11 and second < 0x30 ) {
    put( u' ' ); /* a change of color or style occupies a cell */
  } else if ( first == 0x11 ) {
    put( special_characters[ second - 0x30 ] );
  } else if ( first == 0x12 or first == 0x13 ) {
    /* follows, and replaces, an approximation for decoders without it */
    backspace();
    put( first == 0x12 ? extended_spanish_french[ second - 0x20 ]
                       : extended_portuguese_german[ second - 0x20 ] );
  } else if ( first == 0x14 and second < 0x30 ) {
    miscellaneous_control( second );
  } else if ( first == 0x17 and second >= 0x21 and second <= 0x23 ) {
    column_ = min( column_ + (second - 0x20), num_columns - 1 );
  }
}

void CaptionDecoder::miscellaneous_control( const uint8_t second )
{
  switch ( second ) {
  case 0x20: /* resume caption loading */
    mode_ = Mode::PopOn;
    break;
  case 0x21:
    backspace();
    break;
  case 0x24: /* delete to end of row */
    if ( mode_ != Mode::None and mode_ != Mode::Text ) {
      auto & cells = page()[ row_ ];
      fill( cells.begin() + column_, cells.end(), 0 );
    }
    break;
  case 0x25: /* roll-up captions with 2, 3 or 4 rows */
  case 0x26:
  case 0x27:
    set_roll_up( second - 0x23 );
    break;
  case 0x29: /* resume direct captioning */
    mode_ = Mode::PaintOn;
    break;
  case 0x2a: /* text restart */
  case 0x2b: /* resume text display */
    mode_ = Mode::Text;
    break;
  case 0x2c: /* erase displayed memory */
    displayed_ = {};
    flipped_ = true;
    break;
  case 0x2d:
    carriage_return();
    break;
  case 0x2e: /* erase non-displayed memory */
    hidden_ = {};
    break;
  case 0x2f: /* end of caption: flip memories */
    swap( displayed_, hidden_ );
    mode_ = Mode::PopOn;
    flipped_ = true;
    break;
  default:
    break;
  }
}

void CaptionDecoder::preamble( const uint8_t first, const uint8_t second )
{
  /* row of each first byte (0x10 to 0x17), numbered from 0 */
  static const unsigned int rows[] = { 10, 0, 2, 11, 13, 4, 6, 8 };

  if ( mode_ == Mode::None or mode_ == Mode::Text ) {
    return;
  }

  unsigned int row = rows[ first & 0x07 ];
  if ( first != 0x10 and second & 0x20 ) {
    row++;
  }

  if ( mode_ == Mode::RollUp ) {
    move_roll_up_window( row );
  } else {
    row_ = row;
  }

  /* otherwise the code sets a color, starting from the first column */
  column_ = second & 0x10 ? ((second & 0x0e) >> 1) * 4 : 0;
}

void CaptionDecoder::set_roll_up( const unsigned int rows )
{
  if ( mode_ != Mode::RollUp ) {
    mode_ = Mode::RollUp;
    displayed_ = {};
    hidden_ = {};
    row_ = num_rows - 1;
    column_ = 0;
  }

  roll_up_rows_ = rows;
  row_ = max( row_, roll_up_rows_ - 1 );

  /* only the window may contain captions */
  for ( unsigned int row = 0; row < num_rows; row++ ) {
    if ( row > row_ or row + roll_up_rows_ <= row_ ) {
      displayed_[ row ] = {};
    }
  }
}

void CaptionDecoder::move_roll_up_window( const unsigned int new_base_row )
{
  const unsigned int base_row = max( new_base_row, roll_up_rows_ - 1 );
  if ( base_row == row_ ) {
    return;
  }

  Page moved {};
  for ( unsigned int i = 0; i < roll_up_rows_; i++ ) {
    moved[ base_row - i ] = displayed_[ row_ - i ];
  }

  displayed_ = moved;
  row_ = base_row;
}

void CaptionDecoder::carriage_return()
{
  if ( mode_ != Mode::RollUp ) {
    return;
  }

  for ( unsigned int row = row_ + 1 - roll_up_rows_; row < row_; row++ ) {
    displayed_[ row ] = displayed_[ row + 1 ];
  }
  displayed_[ row_ ] = {};
  column_ = 0;
}

void CaptionDecoder::put( const char16_t code_point )
{
  if ( mode_ == Mode::None or mode_ == Mode::Text ) {
    return;
  }

  /* characters past the last column overwrite it */
  page()[ row_ ][ column_ ] = code_point;
  column_ = min( column_ + 1, num_columns - 1 );
}

void CaptionDecoder::backspace()
{
  if ( mode_ == Mode::None or mode_ == Mode::Text or column_ == 0 ) {
    return;
  }

  column_--;
  page()[ row_ ][ column_ ] = 0;
}

vector<CaptionRow> CaptionDecoder::displayed() const
{
  const auto blank = []( const char16_t c ) {
    return c == 0 or c == u' ' or c == u'\u00a0';
  };

  vector<CaptionRow> ret;

  for ( unsigned int row = 0; row < num_rows; row++ ) {
    const auto & cells = displayed_[ row ];

    const auto begin = find_if_not( cells.begin(), cells.end(), blank );
    const auto end = find_if_not( cells.rbegin(), cells.rend(), blank ).base();
    if ( begin >= end ) {
      continue;
    }

    string text;
    for ( auto cell = begin; cell != end; cell++ ) {
      append_utf8( text, *cell ? *cell : u' ' );
    }

    ret.push_back( { row, static_cast<unsigned int>( begin - cells.begin() ),
                     move( text ) } );
  }

  return ret;
}

bool CaptionDecoder::take_flipped()
{
  const bool ret = flipped_;
  flipped_ = false;
  return ret;
}

void CaptionWriter::decode( const string & cc_data )
{
  for ( size_t i = 0; i + 3 <= cc_data.size(); i += 3 ) {
    const bool cc_valid = cc_data[ i ] & 0x04;
    const uint8_t cc_type = cc_data[ i ] & 0x03;

    /* type 0 is field 1 of CEA-608, which carries CC1 */
    if ( cc_valid and cc_type == 0
         and decoder_.decode( cc_data[ i + 1 ], cc_data[ i + 2 ] ) ) {
      data_received_ = true;
    }
  }
}

void CaptionWriter::advance( const uint64_t timestamp )
{
  if ( data_received_ ) {
    data_received_ = false;
    last_data_timestamp_ = timestamp;
  } else if ( timestamp - last_data_timestamp_ > silence_timeout ) {
    decoder_.erase_displayed();
  }

  const bool flipped = decoder_.take_flipped();
  if ( not flipped and timestamp - last_change_ < min_update_interval ) {
    return;
  }

  vector<CaptionRow> rows = decoder_.displayed();
  if ( rows == current_rows_ ) {
    return;
  }

  end_current_cue( timestamp );
  current_rows_ = move( rows );
  last_change_ = timestamp;
}

void CaptionWriter::end_current_cue( const uint64_t timestamp )
{
  if ( not current_rows_.empty() and timestamp > current_start_ ) {
    cues_.push_back( { current_start_, timestamp, current_rows_ } );
  }

  current_start_ = timestamp;
}

void CaptionWriter::write_chunk( const uint64_t start, const uint64_t end )
{
  /* a cue that outlasts the chunk continues as a new cue in the next one, so
     that every chunk can be displayed on its own */
  end_current_cue( end );

  json chunk = json::array();
  for ( const auto & cue : cues_ ) {
    json rows = json::array();
    for ( const auto & row : cue.rows ) {
      rows.push_back( { { "row", row.row }, { "column", row.column },
                        { "text", row.text } } );
    }
    chunk.push_back( { { "start", cue.start }, { "end", cue.end },
                       { "rows", move( rows ) } } );
  }
  cues_.clear();

  /* captions are optional: failing to write them must not stop the channel */
  try {
    /* .chk is among the extensions that the cleaner cron job removes */
    const string filename = to_string( start ) + ".chk";
    const string output_dir = tmp_directory_.empty() ? directory_ : tmp_directory_;
    const string output_path = output_dir + "/" + filename;

    FileDescriptor output { CheckSystemCall( "open (" + output_path + ")",
                                             open( output_path.c_str(),
                                                   O_WRONLY | O_CREAT | O_TRUNC,
                                                   S_IRUSR | S_IWUSR ) ) };
    output.write( chunk.dump() );
    output.close();

    if ( output_dir != directory_ ) {
      fs::rename( output_path, fs::path( directory_ ) / filename );
    }
  } catch ( const exception & e ) {
    print_exception( "captions", e );
  }
}
