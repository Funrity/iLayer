// iLayer addition (not part of Apple's sources): one-shot LZVN buffer decoder
// built on Apple's lzvn_decode(), equivalent to the lzvn_decode_buffer()
// declared in lzfse_internal.h. Released under the same BSD license as LZFSE.
#include <string.h>

#include "lzvn_decode_base.h"

size_t lzvn_decode_buffer(void *__restrict dst, size_t dst_size,
                          const void *__restrict src, size_t src_size) {
  lzvn_decoder_state state;
  memset(&state, 0, sizeof(state));
  state.src = (const unsigned char *)src;
  state.src_end = state.src + src_size;
  state.dst = state.dst_begin = (unsigned char *)dst;
  state.dst_end = state.dst + dst_size;
  lzvn_decode(&state);
  return (size_t)(state.dst - state.dst_begin);
}
