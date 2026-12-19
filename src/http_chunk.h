#pragma once

#include <stddef.h>
#include <stdint.h>

// Incremental HTTP chunk framing. The caller only feeds framing bytes here
// and reads payload directly into its existing audio buffer.
class HttpChunk {
 public:
  bool needsFraming() const { return state == Size || state == DataCR || state == DataLF; }
  bool finished() const { return state == Finished; }
  bool failed() const { return state == Failed; }
  size_t remaining() const { return state == Data ? bytes : 0; }

  void delimiter(char ch) {
    switch (state) {
      case DataCR:
        state = ch == '\r' ? DataLF : Failed;
        break;
      case DataLF:
        state = ch == '\n' ? Size : Failed;
        break;
      case Size:
        if (++lineBytes > 128) {
          state = Failed;
        } else if (lineCR) {
          state = ch == '\n' && digits ? (bytes ? Data : Finished) : Failed;
          lineBytes = 0;
          digits = 0;
          lineCR = false;
          extension = false;
        } else if (ch == '\r') {
          lineCR = true;
        } else if (ch == '\n') {
          state = Failed;
        } else if (ch == ';' && digits) {
          extension = true;
        } else if (!extension) {
          const int digit = ch >= '0' && ch <= '9' ? ch - '0' :
                            ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
                            ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
          if (digit < 0 || digits == 8) state = Failed;
          else { bytes = (bytes << 4) | (uint32_t)digit; digits++; }
        }
        break;
      default:
        break;
    }
  }

  void consume(size_t count) {
    bytes -= count;
    if (!bytes) state = DataCR;
  }

 private:
  enum State : uint8_t { Size, Data, DataCR, DataLF, Finished, Failed };
  State state = Size;
  uint32_t bytes = 0;
  uint8_t lineBytes = 0;
  uint8_t digits = 0;
  bool lineCR = false;
  bool extension = false;
};
