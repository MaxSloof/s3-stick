#pragma once
#include <stdio.h>
#include <string.h>

// Reads what server/bridge.py sends the stick over USB serial or Bluetooth. Kept free of hardware so it can be
// tested on the host. The stick sends "POST <no> <length> <path>\n" and the request body; the bridge answers with
//   "HI\n"                          once a second: a bridge is listening
//   "DATA <no> <length>\n" + bytes  a piece of the relay's reply, sent only when its status is 200
//   "END <no> <status>\n"           the reply is complete: the relay's HTTP status, or -1 if it was unreachable
// <no> repeats the request's number, so the reply to a request the stick gave up on is not mistaken for the next.
namespace bridge {

const unsigned MAX_DATA = 4096; // the bridge never sends more in one piece; a larger length means a garbled line

struct Parser {
  enum Event { NONE, HELLO, BYTE, END };
  unsigned no = 0; // the request this BYTE or END belongs to
  int status = 0;  // with END

  Event feed(char c) {
    if (left) {
      left--;
      return BYTE;
    }
    if (c != '\n') {
      if (len < sizeof line - 1) line[len++] = c;
      return NONE;
    }
    line[len] = 0;
    len = 0;
    unsigned n, size;
    int s;
    if (!strcmp(line, "HI")) return HELLO;
    if (sscanf(line, "DATA %u %u", &n, &size) == 2 && size <= MAX_DATA) {
      no = n;
      left = size;
    } else if (sscanf(line, "END %u %d", &n, &s) == 2) {
      no = n;
      status = s;
      return END;
    }
    return NONE; // anything else, such as the tail of a reply that began before this parser started
  }

private:
  char line[40];
  unsigned len = 0, left = 0;
};

}  // namespace bridge
