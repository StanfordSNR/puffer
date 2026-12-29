/* -*-mode:c++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */

#ifndef CAPTIONS_HH
#define CAPTIONS_HH

#include "config.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#ifdef HAVE_STRING_VIEW
#include <string_view>
using std::string_view;
#elif HAVE_EXPERIMENTAL_STRING_VIEW
#include <experimental/string_view>
using std::experimental::string_view;
#endif

/* return the cc_data (ATSC A/53 Part 4) of the MPEG-2 picture that starts in
   video_data: a sequence of 3-byte constructs, or empty if there is none */
std::string extract_cc_data( const string_view & video_data );

struct CaptionRow
{
  unsigned int row;    /* 0 (top) to 14 */
  unsigned int column; /* 0 (left) to 31 */
  std::string text;    /* UTF-8 */

  bool operator==( const CaptionRow & o ) const
  {
    return row == o.row and column == o.column and text == o.text;
  }
};

/* Decodes CC1, the primary-language caption service of CEA-608 ("line 21").
   Colors, italics and underlines are ignored. */
class CaptionDecoder
{
public:
  static constexpr unsigned int num_rows = 15;
  static constexpr unsigned int num_columns = 32;

  /* decode a pair of bytes from field 1; returns false if it was padding */
  bool decode( const uint8_t first, const uint8_t second );

  /* what is on screen now */
  std::vector<CaptionRow> displayed() const;

  void erase_displayed() { displayed_ = {}; }

  /* whether captions were flipped or erased since the last call, i.e., the
     change on screen was meant to be instantaneous */
  bool take_flipped();

private:
  enum class Mode { None, PopOn, RollUp, PaintOn, Text };

  /* Unicode code points; 0 is a transparent cell */
  using Page = std::array<std::array<char16_t, num_columns>, num_rows>;

  Page displayed_ {};
  Page hidden_ {};

  Mode mode_ { Mode::None };
  bool channel_1_ { true };
  bool flipped_ { false };

  unsigned int row_ { num_rows - 1 };
  unsigned int column_ { 0 };
  unsigned int roll_up_rows_ { 2 };

  uint16_t last_control_ { 0 };

  Page & page() { return mode_ == Mode::PopOn ? hidden_ : displayed_; }

  void put( const char16_t code_point );
  void backspace();
  void control( const uint8_t first, const uint8_t second );
  void miscellaneous_control( const uint8_t second );
  void preamble( const uint8_t first, const uint8_t second );
  void set_roll_up( const unsigned int rows );
  void move_roll_up_window( const unsigned int new_base_row );
  void carriage_return();
};

/* Writes captions in chunks that match the video chunks one to one */
class CaptionWriter
{
public:
  /* output to tmp_directory first (if not empty) and then move */
  CaptionWriter( const std::string & directory,
                 const std::string & tmp_directory )
    : directory_( directory ), tmp_directory_( tmp_directory )
  {}

  /* cc_data of the next picture in display order */
  void decode( const std::string & cc_data );

  /* must be called for every output frame; timestamps are in 90 kHz */
  void advance( const uint64_t timestamp );

  /* write the captions of the video chunk that spans [start, end) */
  void write_chunk( const uint64_t start, const uint64_t end );

private:
  struct Cue
  {
    uint64_t start;
    uint64_t end;
    std::vector<CaptionRow> rows;
  };

  std::string directory_;
  std::string tmp_directory_;

  CaptionDecoder decoder_ {};
  bool data_received_ { false };
  uint64_t last_data_timestamp_ { 0 };

  /* the cue on screen, and when it appeared (or its chunk started) */
  std::vector<CaptionRow> current_rows_ {};
  uint64_t current_start_ { 0 };
  uint64_t last_change_ { 0 };

  std::vector<Cue> cues_ {};

  void end_current_cue( const uint64_t timestamp );
};

#endif /* CAPTIONS_HH */
