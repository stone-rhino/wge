/**
 * Copyright (c) 2024-2026 Stone Rhino and contributors.
 *
 * MIT License (http://opensource.org/licenses/MIT)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
 * associated documentation files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute,
 * sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
 * NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#pragma once

#include <string>
#include <string_view>

#include "src/common/string.h"
#include "src/transformation/stream_util.h"

// deleting all backslashes [\]
// deleting all double quotes ["]
// deleting all single quotes [']
// deleting all carets [^]
// deleting spaces before a slash /
// deleting spaces before an open parentesis [(]
// replacing all commas [,] and semicolon [;] into a space
// replacing all multiple spaces (including tab, newline, etc.) into one space
// transform all characters to lowercase
// clang-format off
%%{
  machine cmd_line;

  action exec_transformation {
    result.resize(input.size());
    r = result.data();
    if(ts > input.data()){
      memcpy(r, input.data(), ts - input.data());
      r += ts - input.data();
    }
    fexec ts;
    fgoto transformation;
  }

  action skip {}
  action append_space {
    if (!has_space) {
      *r++ = ' ';
      has_space = true;
    }
  }
  action emit_lowered_char {
    if (fc == '/' || fc == '(') {
      if (has_space) {
        r--; /* remove previous space */
      }
      *r++ = fc;
    } else {
      *r++ = static_cast<char>(Wge::Common::asciiToLower(static_cast<unsigned char>(fc)));
    }
    has_space = false;
  }

  # prescan
  main := |*
    [\\"'^] => exec_transformation;
    ' '? [\t\r\n,;] => exec_transformation;
    ' ' [ \\"'^(/] => exec_transformation;
    [A-Z] => exec_transformation;
    any => skip;
  *|;

  transformation := |*
    [ \t\r\n,;]+ => append_space;
    [\\"'^] => skip;
    any => emit_lowered_char;
  *|;
}%%
%% write data;
// clang-format on

static bool cmdLine(std::string_view input, std::string& result) {
  result.clear();
  char* r = nullptr;

  const char* p = input.data();
  const char* pe = p + input.size();
  const char* eof = pe;
  const char *ts, *te;
  int cs, act;
  bool has_space = false;
  // clang-format off
  %% write init;
  %% write exec;
  // clang-format on

  if (r) {
    result.resize(r - result.data());
    return true;
  }

  return false;
}

// clang-format off
%%{
  machine cmd_line_stream;

  action skip {}
  action tolower {
    result += static_cast<char>(Wge::Common::asciiToLower(static_cast<unsigned char>(fc)));
  }

  main := |*
    [\\"'^] => skip;
    [ \t\r\n,;] => {
      if(result.empty() || result.back() != ' ') {
        result += ' ';
      }
    };
    [/(] => {
      if(!result.empty() && result.back() == ' ') {
        result.pop_back();
      }
      result += fc;
    };
    any => tolower;
  *|;
}%%
%% write data;
// clang-format on

static std::unique_ptr<Wge::Transformation::StreamState,
                       std::function<void(Wge::Transformation::StreamState*)>>
cmdLineNewStream() {
  return std::make_unique<Wge::Transformation::StreamState>();
}

static Wge::Transformation::StreamResult cmdLineStream(std::string_view input, std::string& result,
                                                       Wge::Transformation::StreamState& state,
                                                       bool end_stream) {
  using namespace Wge::Transformation;

  // The stream is not valid
  if (state.state_.test(static_cast<size_t>(StreamState::State::INVALID)))
    [[unlikely]] { return StreamResult::INVALID_INPUT; }

  // The stream is complete, no more data to process
  if (state.state_.test(static_cast<size_t>(StreamState::State::COMPLETE)))
    [[unlikely]] { return StreamResult::SUCCESS; }

  // In the stream mode, we can't operate the raw pointer of the result directly simular to the
  // block mode since we can't guarantee reserve enough space in the result string. Instead, we
  // will use the string's append method to add the transformed data. Although this is less
  // efficient than using a raw pointer, it is necessary to ensure the safety of the stream
  // processing.
  result.reserve(result.size() + input.size());

  const char* p = input.data();
  const char* ps = p;
  const char* pe = p + input.size();
  const char* eof = end_stream ? pe : nullptr;
  const char *ts, *te;
  int cs, act;

  // clang-format off
  %% write init;
  recoverStreamState(state, input, ps, pe, eof, p, cs, act, ts, te, end_stream);
  %% write exec;
  // clang-format on

  return saveStreamState(state, cs, act, ps, pe, ts, te, end_stream);
}