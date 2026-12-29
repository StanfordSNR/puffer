/* -*-mode:c++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "captions.hh"
#include "filesystem.hh"
#include "json.hpp"

using namespace std;
using json = nlohmann::json;

static const uint64_t frame = 3003;     /* 1/29.97 s in 90 kHz */
static const uint64_t chunk = 180180;   /* 60 frames */

static void expect( const string & name, const string & actual, const string & expected )
{
  if ( actual != expected ) {
    cerr << name << ": expected [" << expected << "], got [" << actual << "]" << endl;
    exit( EXIT_FAILURE );
  }
}

static uint8_t with_parity( const uint8_t c )
{
  return __builtin_parity( c ) ? c : c | 0x80;
}

/* control codes, which are sent twice in a row */
static const vector<uint16_t> RCL { 0x1420, 0x1420 }, EOC { 0x142f, 0x142f },
  EDM { 0x142c, 0x142c }, ENM { 0x142e, 0x142e }, RU2 { 0x1425, 0x1425 },
  RU3 { 0x1426, 0x1426 }, RDC { 0x1429, 0x1429 }, CR { 0x142d, 0x142d },
  BS { 0x1421, 0x1421 }, row_14_indent_4 { 0x1452, 0x1452 },
  row_15 { 0x1470, 0x1470 }, row_1 { 0x1150, 0x1150 }, tab_2 { 0x1722, 0x1722 };

static vector<uint16_t> text( string s )
{
  if ( s.size() % 2 ) {
    s += '\0';
  }

  vector<uint16_t> ret;
  for ( size_t i = 0; i < s.size(); i += 2 ) {
    ret.push_back( (uint8_t( s[ i ] ) << 8) | uint8_t( s[ i + 1 ] ) );
  }
  return ret;
}

static vector<uint16_t> sequence( const vector<vector<uint16_t>> & parts )
{
  vector<uint16_t> ret;
  for ( const auto & part : parts ) {
    ret.insert( ret.end(), part.begin(), part.end() );
  }
  return ret;
}

static string to_string( const vector<CaptionRow> & rows )
{
  string ret;
  for ( const auto & r : rows ) {
    ret += (ret.empty() ? "" : "|") + std::to_string( r.row ) + ","
           + std::to_string( r.column ) + ":" + r.text;
  }
  return ret;
}

static void feed( CaptionDecoder & decoder, const vector<uint16_t> & pairs )
{
  for ( const uint16_t pair : pairs ) {
    decoder.decode( with_parity( pair >> 8 ), with_parity( pair & 0xff ) );
  }
}

static string display( const vector<vector<uint16_t>> & parts )
{
  CaptionDecoder decoder;
  feed( decoder, sequence( parts ) );
  return to_string( decoder.displayed() );
}

static void test_decoder()
{
  /* pop-on captions are hidden until they are complete */
  expect( "pop-on, loading", display( { RCL, row_15, text( "Hello" ) } ), "" );
  expect( "pop-on", display( { RCL, row_14_indent_4, tab_2, text( "Hello," ),
                               row_15, text( "world" ), EOC } ),
          "13,6:Hello,|14,0:world" );
  expect( "pop-on, erased", display( { RCL, row_15, text( "Hi" ), EOC, EDM } ), "" );
  expect( "pop-on, replaced", display( { RCL, row_15, text( "One" ), EOC, RCL, ENM,
                                         row_15, text( "Two" ), EOC } ), "14,0:Two" );

  /* roll-up captions keep the last few rows */
  expect( "roll-up", display( { RU2, CR, row_15, text( "One" ), RU2, CR, row_15,
                                text( "Two" ), RU2, CR, row_15, text( "Three" ) } ),
          "13,0:Two|14,0:Three" );
  expect( "roll-up, moved", display( { RU2, CR, text( "One" ), CR, text( "Two" ), row_1 } ),
          "0,0:One|1,0:Two" );
  expect( "roll-up, shrunk", display( { RU3, text( "One" ), CR, text( "Two" ), CR,
                                        text( "Three" ), RU2 } ), "13,0:Two|14,0:Three" );

  expect( "paint-on", display( { RDC, row_15, text( "Now" ) } ), "14,0:Now" );
  expect( "backspace", display( { RDC, row_15, text( "Not" ), BS, text( "w" ) } ), "14,0:Now" );

  /* the last column is overwritten rather than wrapped */
  expect( "long row", display( { RDC, row_15, text( string( 32, 'a' ) + "bc" ) } ),
          "14,0:" + string( 31, 'a' ) + "c" );

  /* music note; and an extended character, which replaces the one before it */
  expect( "characters", display( { RDC, row_15, { 0x1137, 0x1137 }, text( " A" ),
                                   { 0x1220, 0x1220 }, text( "\\~" ) } ), "14,0:♪ Áéñ" );

  /* CC2, text mode, and captions that were joined midway are ignored */
  expect( "CC2", display( { RDC, row_15, text( "One" ), { 0x1c29, 0x1c29 },
                            text( "Two" ), RDC, text( "!" ) } ), "14,0:One!" );
  expect( "text mode", display( { { 0x142a, 0x142a }, text( "Text" ) } ), "" );
  expect( "joined midway", display( { row_15, text( "Hello" ), CR } ), "" );

  /* arbitrary input must not access memory out of bounds */
  CaptionDecoder decoder;
  srand( 1 );
  for ( unsigned int i = 0; i < 2000000; i++ ) {
    const uint8_t first = i % 2 ? 0x10 + rand() % 0x10 : rand() % 0x80;
    decoder.decode( with_parity( first ), with_parity( rand() % 0x80 ) );
    if ( i % 1000 == 0 ) {
      decoder.displayed();
    }
  }
}

static void test_extraction()
{
  const string cc = string( "\xfc\x94\x20\xfd\x80\x80", 6 );
  const string user_data = string( "\0\0\1\xb2GA94\3\x42\xff", 11 ) + cc + "\xff";
  const string picture = string( "\0\0\1\0abcd", 8 );
  const string slice = string( "\0\0\1\1xyz", 7 );

  expect( "extraction", extract_cc_data( picture + user_data + slice ), cc );
  expect( "no captions", extract_cc_data( picture + slice ), "" );
  expect( "after slices", extract_cc_data( picture + slice + user_data ), "" );

  /* truncated input */
  const string whole = picture + user_data;
  for ( size_t length = 0; length < whole.size() - 1; length++ ) {
    expect( "truncated", extract_cc_data( string( whole, 0, length ) ), "" );
  }
}

static json read_chunk( const fs::path & dir, const uint64_t timestamp )
{
  ifstream file( dir / (std::to_string( timestamp ) + ".chk") );
  return json::parse( string( istreambuf_iterator<char>( file ), {} ) );
}

static void test_writer()
{
  const fs::path dir = fs::path( getenv( "test_tmpdir" ) ) / "captions_testdir";
  fs::remove_all( dir );
  fs::create_directories( dir / "tmp" );

  CaptionWriter writer { dir.string(), (dir / "tmp").string() };

  /* a caption appears in frame 10 of the first chunk and is never erased */
  const vector<uint16_t> pairs = sequence( { RCL, row_15, text( "Hello" ), EOC } );
  const unsigned int num_chunks = 10;

  for ( unsigned int i = 0; i < num_chunks * chunk / frame; i++ ) {
    const uint64_t timestamp = i * frame;
    const uint16_t pair = i < pairs.size() ? pairs[ i ] : 0;

    writer.decode( { char( 0xfc ), char( with_parity( pair >> 8 ) ),
                     char( with_parity( pair & 0xff ) ) } );
    writer.advance( timestamp );
    if ( (timestamp + frame) % chunk == 0 ) {
      writer.write_chunk( timestamp + frame - chunk, timestamp + frame );
    }
  }

  const string rows = R"("rows":[{"column":0,"row":14,"text":"Hello"}])";
  const uint64_t shown = (pairs.size() - 2) * frame;
  expect( "first chunk", read_chunk( dir, 0 ).dump(),
          "[{\"end\":180180," + rows + ",\"start\":" + std::to_string( shown ) + "}]" );

  /* it continues in the second chunk, but not forever */
  expect( "second chunk", read_chunk( dir, chunk ).dump(),
          "[{\"end\":360360," + rows + ",\"start\":180180}]" );
  expect( "last chunk", read_chunk( dir, (num_chunks - 1) * chunk ).dump(), "[]" );

  /* failing to write must not throw */
  CaptionWriter broken { (dir / "missing").string(), "" };
  broken.write_chunk( 0, chunk );
}

int main()
{
  test_decoder();
  test_extraction();
  test_writer();
  return EXIT_SUCCESS;
}
