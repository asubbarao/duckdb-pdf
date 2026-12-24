#include "vision_helper.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <unistd.h>
static void ask(const char *what, NSString *path) { @autoreleasepool { auto t = std::chrono::steady_clock::now(); std::string e;
  NSArray *l = pdf_ocr::RecognizeInVisionHelper([NSData dataWithContentsOfFile:path], @{@"correction":@YES,@"height":@0,@"orientation":@1,@"languages":@[@"en-US"]}, e);
  printf("%-22s lines=%lu %.2fs %s\n", what, (unsigned long)l.count, std::chrono::duration<double>(std::chrono::steady_clock::now()-t).count(), e.c_str()); fflush(stdout); } }
int main() { NSString *p=@"test/data/barcode_ean13.png"; ask("first",p); ask("second",p); system("pgrep osascript | wc -l");
  system(("pkill -9 -P "+std::to_string(getpid())+" osascript").c_str()); ask("after kill",p);
  sleep(8); system("pgrep osascript | wc -l"); ask("after idle exit",p);
  system(("(sleep 1; pkill -STOP -P "+std::to_string(getpid())+" osascript) &").c_str()); sleep(2); ask("hung helper replaced",p);
  std::thread a[4]; for (auto &x : a) x = std::thread([&]{ ask("threads",@"big.tiff"); }); for (auto &x : a) x.join();
  ask("bad image",@"Makefile"); ask("good after bad",p); }
