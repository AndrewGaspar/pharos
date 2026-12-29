// Runs Fanous's HDR log lines without the game (tools/lab/fanous-hdr-test). The lines go to fanous.log beside the program.
#include <windows.h>

#include <cstdio>

#include "core/log.h"
#include "ports/fanous_hdr.h"

int main() {
  aco::log_init(L"fanous.log");
  fanous::log_hdr(1, 1);
  fanous::log_hdr(1, 1);  // nothing new: no line
  fanous::log_hdr(1, 0);  // the game dropped it
  fanous::watch_hdr(L"");  // here: that it says so in a program that isn't the game
  Sleep(300);
  puts("DONE");
}
