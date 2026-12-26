cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pico2_w CACHE STRING "Pico board" FORCE)

include(${CMAKE_CURRENT_LIST_DIR}/pico_sdk_import.cmake)
project(picowisp C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

# TinyUSB shares one transfer size between IN and OUT. Batch IN only: OUT must
# complete even for a single exact 64-byte host write.
get_target_property(usb_sources tinyusb_device_base INTERFACE_SOURCES)
set(cdc ${usb_sources})
list(FILTER cdc INCLUDE REGEX "/class/cdc/cdc_device[.]c$")
get_filename_component(cdc_dir "${cdc}" DIRECTORY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cdc}")
file(READ "${cdc}" driver)
string(REGEX MATCHALL "epin, CFG_TUD_CDC_EP_BUFSIZE" sites "${driver}")
list(LENGTH sites count)
if(NOT count EQUAL 2)
    message(FATAL_ERROR "Review TinyUSB CDC IN batching: expected two endpoint-buffer sites")
endif()
set(PW_IN_BYTES 2048)
string(REPLACE "epin, CFG_TUD_CDC_EP_BUFSIZE" "epin, ${PW_IN_BYTES}" driver "${driver}")

foreach(site "uint8_t ep_out;" "TUD_EPBUF_DEF(epout, CFG_TUD_CDC_EP_BUFSIZE)" "p_epbuf->epout, CFG_TUD_CDC_EP_BUFSIZE" "tu_fifo_write_n(&p_cdc->rx_ff,")
    string(FIND "${driver}" "${site}" pos)
    if(pos LESS 0)
        message(FATAL_ERROR "Review CDC OUT batching: missing ${site}")
    endif()
endforeach()
string(PREPEND driver "#include \"usb_out.h\"\n")
string(REPLACE "uint8_t ep_out;" "uint8_t ep_out; uint16_t pw_left;" driver "${driver}")
string(REPLACE "TUD_EPBUF_DEF(epout, CFG_TUD_CDC_EP_BUFSIZE)" "TUD_EPBUF_DEF(epout, 1024)" driver "${driver}")
string(REPLACE "p_epbuf->epout, CFG_TUD_CDC_EP_BUFSIZE" "p_epbuf->epout, pw_out_next(p_cdc->pw_left, available)" driver "${driver}")
string(REPLACE "tu_fifo_write_n(&p_cdc->rx_ff," "p_cdc->pw_left = pw_out_remaining(p_epbuf->epout, xferred_bytes, p_cdc->pw_left);
    tu_fifo_write_n(&p_cdc->rx_ff," driver "${driver}")

set(read_fifo "tu_fifo_read_n(&p_cdc->tx_ff, p_epbuf->epin, ${PW_IN_BYTES})")
foreach(site "!tu_fifo_count(&p_cdc->tx_ff)" "${read_fifo}")
    string(FIND "${driver}" "${site}" pos)
    if(pos LESS 0)
        message(FATAL_ERROR "Review CDC IN pull: missing ${site}")
    endif()
endforeach()
string(PREPEND driver "#include \"link.h\"\n")
string(REPLACE "!tu_fifo_count(&p_cdc->tx_ff)" "!link_tx_pending()" driver "${driver}")
string(REPLACE "${read_fifo}" "link_tx_pull(p_epbuf->epin, ${PW_IN_BYTES})" driver "${driver}")
set(batched "${CMAKE_CURRENT_BINARY_DIR}/cdc_batched.c")
file(WRITE "${batched}" "${driver}")
list(REMOVE_ITEM usb_sources "${cdc}")
list(APPEND usb_sources "${batched}")
set_property(TARGET tinyusb_device_base PROPERTY INTERFACE_SOURCES "${usb_sources}")
set_source_files_properties("${batched}" PROPERTIES INCLUDE_DIRECTORIES "${cdc_dir}")

set(controller ${usb_sources})
list(FILTER controller INCLUDE REGEX "/rp2040/rp2040_usb[.]c$")
get_filename_component(controller_dir "${controller}" DIRECTORY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${controller}")
file(READ "${controller}" driver)
set(entry "static void unaligned_memcpy(void *dst, const void *src, size_t n) {")
string(FIND "${driver}" "${entry}" pos)
if(pos LESS 0)
    message(FATAL_ERROR "Review TinyUSB packet copy patch: missing unaligned_memcpy")
endif()
string(REPLACE "${entry}" "${entry}
  if (n == 64 && (((uintptr_t)dst | (uintptr_t)src) & 3u) == 0) {
    __builtin_memcpy(__builtin_assume_aligned(dst, 4), __builtin_assume_aligned(src, 4), 64);
    return;
  }" driver "${driver}")

set(site "uint32_t buf_ctrl = prepare_ep_buffer(ep, 0) | USB_BUF_CTRL_SEL;")
string(FIND "${driver}" "${site}" pos)
if(pos LESS 0)
    message(FATAL_ERROR "Review TinyUSB double buffering patch: missing prepare_ep_buffer")
endif()
string(REPLACE "${site}" [=[if (ep->ep_addr == 0x82 && !ep->rx && ep->wMaxPacketSize == 64 && ep->remaining_len >= 128) {
    // Both buffers are full. Two PID toggles leave next_pid unchanged.
    uint32_t const full = 64u | USB_BUF_CTRL_FULL | USB_BUF_CTRL_AVAIL;
    uint32_t pair = full | (full << 16) | USB_BUF_CTRL_SEL;
    pair |= ep->next_pid ? USB_BUF_CTRL_DATA1_PID : (USB_BUF_CTRL_DATA1_PID << 16);
    if (ep->remaining_len == 128) pair |= USB_BUF_CTRL_LAST << 16;
    unaligned_memcpy(ep->hw_data_buf, ep->user_buf, 64);
    unaligned_memcpy(ep->hw_data_buf + 64, ep->user_buf + 64, 64);
    ep->user_buf += 128;
    ep->remaining_len -= 128;
    *ep->endpoint_control = (ep_ctrl & ~EP_CTRL_INTERRUPT_PER_BUFFER) |
        EP_CTRL_DOUBLE_BUFFERED_BITS | EP_CTRL_INTERRUPT_PER_DOUBLE_BUFFER;
    _hw_endpoint_buffer_control_set_value32(ep, pair);
    return;
  }
  uint32_t buf_ctrl = prepare_ep_buffer(ep, 0) | USB_BUF_CTRL_SEL;]=] driver "${driver}")

set(site "uint32_t __unused buf_ctrl = _hw_endpoint_buffer_control_get_value32(ep);")
string(FIND "${driver}" "${site}" pos)
if(pos LESS 0)
    message(FATAL_ERROR "Review TinyUSB IN completion patch: missing buffer control read")
endif()
string(REPLACE "${site}" "${site}
  // Both banks must have returned to the CPU with exactly one full packet each.
  uint32_t const mask = USB_BUF_CTRL_LEN_MASK | USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL;
  if (ep->ep_addr == 0x82 && !ep->rx && ep->wMaxPacketSize == 64 &&
      (buf_ctrl & (mask | (mask << 16))) == (64u | (64u << 16)) &&
      (*ep->endpoint_control & EP_CTRL_DOUBLE_BUFFERED_BITS)) {
    ep->xferred_len += 128;
    return;
  }" driver "${driver}")

set(site "  _hw_endpoint_xfer_sync(ep);")
string(FIND "${driver}" "${site}" pos)
if(pos LESS 0)
    message(FATAL_ERROR "Review TinyUSB OUT continuation patch: missing endpoint transfer sync")
endif()
string(REPLACE "${site}" [=[  // Only continue a full single-buffered CDC OUT transfer. Keep short packets on the SDK path.
  if (ep->ep_addr == 0x02 && ep->rx && ep->wMaxPacketSize == 64 && ep->remaining_len >= 64 &&
      !(*ep->endpoint_control & EP_CTRL_DOUBLE_BUFFERED_BITS)) {
    uint32_t const done = _hw_endpoint_buffer_control_get_value32(ep);
    if ((done & (USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_FULL | USB_BUF_CTRL_LEN_MASK)) == (USB_BUF_CTRL_FULL | 64u)) {
      unaligned_memcpy(ep->user_buf, ep->hw_data_buf, 64);
      ep->user_buf += 64;
      ep->xferred_len += 64;
      ep->remaining_len -= 64;
      uint32_t next = USB_BUF_CTRL_SEL | USB_BUF_CTRL_AVAIL | 64u;
      if (ep->next_pid) next |= USB_BUF_CTRL_DATA1_PID;
      ep->next_pid ^= 1u;
      if (!ep->remaining_len) next |= USB_BUF_CTRL_LAST;
      _hw_endpoint_buffer_control_set_value32(ep, next);
      hw_endpoint_lock_update(ep, -1);
      return false;
    }
  }
  _hw_endpoint_xfer_sync(ep);]=] driver "${driver}")

set(fast_usb "${CMAKE_CURRENT_BINARY_DIR}/rp_usb_copy64.c")
file(WRITE "${fast_usb}" "${driver}")
list(REMOVE_ITEM usb_sources "${controller}")
set_property(TARGET tinyusb_device_base PROPERTY INTERFACE_SOURCES "${usb_sources};${fast_usb}")
set_source_files_properties("${fast_usb}" PROPERTIES INCLUDE_DIRECTORIES "${controller_dir}")

add_executable(picowisp
    src/main.c
    src/usb_descriptors.c
    src/config_store.c
    src/device_settings.c
    src/wifi_manager.c
    src/protocol.c
    src/link.c
    src/service.c
    src/tcp_bridge.c
)

target_compile_definitions(picowisp PRIVATE PICO_CORE1_STACK_SIZE=4096)
target_include_directories(picowisp PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src)
target_compile_options(picowisp PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
)

# UART is only for local diagnostics. The USB CDC interface belongs to the
# binary protocol and is driven directly through TinyUSB.
pico_enable_stdio_uart(picowisp 1)
pico_enable_stdio_usb(picowisp 0)

target_link_libraries(picowisp PRIVATE
    pico_stdlib
    hardware_flash
    pico_cyw43_arch_lwip_poll
    tinyusb_device
    pico_multicore
    pico_flash
)

pico_add_extra_outputs(picowisp)
