#pragma once

// Where we are in the settings screen. Kept free of hardware so it can be tested on the host.
namespace menu {

enum Page { CLOSED, ROOT, COMPUTERS, COMPUTER, WIFI };

struct State {
  Page page = CLOSED;
  int cursor = 0;
  int parent[WIFI + 1] = {};  // cursor to restore when going back from a page

  void enter(Page next) {
    parent[next] = cursor;
    page = next;
    cursor = 0;
  }
  void back() {
    if (page == CLOSED) return;
    cursor = parent[page];
    page = page == ROOT ? CLOSED : page == COMPUTER ? COMPUTERS : ROOT;
  }
  void next(int items) { cursor = (cursor + 1) % items; }
  // First item to draw so that the cursor stays on screen.
  int top(int rows) const { return cursor < rows ? 0 : cursor - rows + 1; }
};

}  // namespace menu
