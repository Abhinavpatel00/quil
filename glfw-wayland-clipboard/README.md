# Wayland Clipboard Fix for GLFW: Technical Analysis, Protocol Spec & Patch

This directory contains the complete technical analysis, Wayland specification references, upstream GLFW patch, and standalone regression test case for the Wayland clipboard hang/freeze issue.

---

## 1. Executive Summary & Problem Description

### The Problem
When copying text in an application powered by GLFW on Wayland (such as Quill/Mu) and attempting to paste (`Ctrl+V`) into a web browser (e.g., Chromium, Google Chrome, Firefox, Brave, Edge) or other Wayland/Xwayland applications:
1. **The browser / receiving application hangs or freezes completely.**
2. On some compositors, the entire desktop UI or the browser's UI thread enters an unrecoverable stall waiting for clipboard data.
3. Conversely, pasting text copied from external apps into GLFW occasionally returned empty string or failed silently.

---

## 2. Root Cause Analysis: How Wayland Clipboard Works & Why Browsers Hung

Unlike X11 or Windows where clipboard data can be stored globally in a server-side buffer, **Wayland uses an asynchronous, cooperative inter-process pipe transfer protocol**.

### The Wayland Clipboard Lifecycle

```
[ Copying App (GLFW) ]               [ Wayland Compositor ]              [ Pasting App (Browser) ]
         |                                     |                                    |
  1. Creates wl_data_source                    |                                    |
  2. Advertises MIME types                     |                                    |
  3. wl_data_device.set_selection ------------>|                                    |
         |                                     |---- 4. wl_data_device.selection -->|
         |                                     |        (with wl_data_offer)        |
         |                                     |                                    |
         |                                     |        [User presses Ctrl+V]       |
         |                                     |                                    |
         |                                     |<--- 5. wl_data_offer.receive ------|
         |                                     |        (passes write-end of pipe)  |
         |<--- 6. wl_data_source.send ---------|                                    |
         |        (fd, requested MIME)         |                                    |
         |                                     |                                    |
  7. Writes text to fd                         |        8. Blocks in read(pipe_in)  |
  8. Closes fd (signals EOF) =====================================================> |
         |                                     |        9. Browser receives EOF and |
         |                                     |           inserts text into page   |
```

### The 5 Upstream GLFW Flaws That Caused the Hang

#### Flaw 1: Missing `flushDisplay()` (Buffered IPC Deadlock)
- **What happened:** In `_glfwSetClipboardStringWayland`, GLFW created the `wl_data_source`, advertised MIME types, and called `wl_data_device_set_selection()`.
- **The flaw:** Wayland messages are buffered client-side in memory by `libwayland-client`. GLFW did **not** call `flushDisplay()` (which calls `wl_display_flush()`).
- **The consequence:** Unless an unrelated render loop frame or event pump immediately flushed the socket, the selection request remained stuck in GLFW's outgoing buffer. When the user alt-tabbed to the browser and hit `Ctrl+V`, the compositor had not yet been notified of the new selection. The browser was handed an invalid or stale offer, stalling the paste handshake.

#### Flaw 2: Strict MIME Type Rejection & Browser Stalls
- **What happened:** Upstream GLFW only advertised a single MIME type: `"text/plain;charset=utf-8"`.
- **The flaw:** In `dataSourceHandleSend()`:
  ```c
  if (_glfw.wl.selectionSource != source ||
      strcmp(mimeType, "text/plain;charset=utf-8") != 0)
  {
      close(fd);
      return;
  }
  ```
- **The consequence:**
  - Modern web browsers (Chromium/Blink, Gecko/Firefox, WebKitGTK) and Xwayland clients negotiate clipboard formats across a standard priority list: `text/plain;charset=utf-8`, `text/plain`, `UTF8_STRING`, `STRING`, and `TEXT`.
  - When Chromium/Xwayland requested `text/plain` or `UTF8_STRING`, GLFW rejected the request and immediately closed the file descriptor without writing any data.
  - In Chromium and certain GTK/Qt clipboard reader loops, an unexpected 0-byte pipe closure on a primary MIME type triggers synchronous fallback retries or deadlocks the browser's UI thread while waiting for expected plain text bytes.

#### Flaw 3: Blocking Pipe Writes & Unhandled `EAGAIN`
- **What happened:** In `dataSourceHandleSend()`, GLFW wrote to the pipe in a loop:
  ```c
  while (length > 0)
  {
      const ssize_t result = write(fd, string, length);
      if (result < 0)
      {
          if (errno == EINTR) continue;
          break;
      }
      length -= result;
      string += result;
  }
  close(fd);
  ```
- **The flaw:**
  - Standard Linux pipes have a capacity of 64 KB (`65,536` bytes).
  - If a client passed a non-blocking pipe (`O_NONBLOCK`), partial writes produced `EAGAIN` / `EWOULDBLOCK`. Upstream GLFW treated this as an error, aborted, and closed the pipe, sending truncated data.
  - If the receiving client was slow or temporarily stalled, `write()` on a blocking pipe could block indefinitely inside GLFW, freezing the editor.
- **The fix:** Added `poll(&pfd, 1, 1000)` with a 1-second timeout when `EAGAIN` or `EWOULDBLOCK` occurs, allowing large or streamed transfers to succeed cleanly.

#### Flaw 4: Inverted Internal Check in `_glfwGetClipboardStringWayland`
- **What happened:** Upstream GLFW checked:
  ```c
  if (!_glfw.wl.selectionOffer)
      return NULL;
  if (_glfw.wl.selectionSource)
      return _glfw.wl.clipboardString;
  ```
- **The flaw:** `_glfw.wl.selectionOffer` only exists when an **external** Wayland client sets the selection. When GLFW itself owns the selection (`_glfw.wl.selectionSource != NULL`), `_glfw.wl.selectionOffer` is `NULL`.
- **The consequence:** Calling `glfwGetClipboardString()` immediately after `glfwSetClipboardString()` returned `NULL`, breaking in-app clipboard verification and paste within the application.
- **The fix:** Check `_glfw.wl.selectionSource` first.

#### Flaw 5: Asymmetric Incoming MIME Handling
- When reading from an external app that only offered `text/plain` or `UTF8_STRING`, GLFW ignored the offer because it hardcoded `strcmp(mimeType, "text/plain;charset=utf-8") == 0`.
- Recorded the accepted MIME type in `selectionMime` so `readDataOfferAsString` queries the matching format.

---

## 3. Wayland Core Protocol Specification References

All requirements and behaviors are governed by the **Wayland Core Protocol** (`wayland.xml`), specifically the `wl_data_device_manager`, `wl_data_device`, `wl_data_source`, and `wl_data_offer` interfaces.

### 1. `wl_data_device.set_selection`
```xml
<request name="set_selection">
  <description summary="copy data to the selection">
    This request asks the compositor to set the selection to the data from
    the source on behalf of the client.
    To have the selection cleared, then the client must pass a NULL source,
    never an empty source.
    The serial parameter must match that of a valid input event.
  </description>
  <arg name="source" type="object" interface="wl_data_source" allow-null="true"/>
  <arg name="serial" type="uint" summary="serial number of the input event"/>
</request>
```
* **Protocol Requirement:** The request is queued. Without `wl_display_flush()`, the compositor is unaware of the selection update until the next roundtrip.

### 2. `wl_data_source.offer`
```xml
<request name="offer">
  <description summary="add an offered mime type">
    This request adds a mime type to the set of offered types.
    The client must call this for each mime type it supports.
  </description>
  <arg name="mime_type" type="string" summary="mime type offered by data source"/>
</request>
```
* **FreeDesktop / ICCCM Standard:** To interoperate with all Wayland clients and X11 clients (via Xwayland), sources must offer:
  - `text/plain;charset=utf-8`
  - `text/plain`
  - `UTF8_STRING`
  - `STRING`
  - `TEXT`

### 3. `wl_data_source.send`
```xml
<event name="send">
  <description summary="send the data">
    Request for data from the client. Send the specified mime type over the
    passed file descriptor, then close it.
  </description>
  <arg name="mime_type" type="string" summary="mime type for the data"/>
  <arg name="fd" type="fd" summary="file descriptor for the data"/>
</event>
```
* **Protocol Requirement:** The target application reads from the pipe until EOF. The source **MUST close the file descriptor when done** to signal EOF. If the file descriptor is closed prematurely or left unwritten, the reader deadlocks waiting for EOF.

---

## 4. The Upstream Patch

The patch file [`0001-Wayland-Fix-clipboard-hang-MIME-type-negotiation-and.patch`](file:///home/lk/quil/glfw-wayland-clipboard/0001-Wayland-Fix-clipboard-hang-MIME-type-negotiation-and.patch) is included in this directory.

### Summary of Changes

| File | Modification | Purpose |
| :--- | :--- | :--- |
| `src/wl_platform.h` | Added `char mime[64];` to `_GLFWofferWayland` and `_GLFWlibraryWayland` | Preserves negotiated MIME type across offer and selection callbacks. |
| `src/wl_window.c` | Added `text/plain`, `UTF8_STRING`, `STRING`, `TEXT` to `wl_data_source_offer` | Ensures all browsers, terminals, and Xwayland apps find an acceptable format. |
| `src/wl_window.c` | Added matching MIME acceptance in `dataSourceHandleSend` | Allows data delivery when browsers request standard fallbacks. |
| `src/wl_window.c` | Added `flushDisplay()` after `wl_data_device_set_selection` | Prevents client-side IPC buffering and guarantees immediate compositor notification. |
| `src/wl_window.c` | Added `poll()` on `EAGAIN` / `EWOULDBLOCK` in pipe write loop | Prevents pipe buffer stalls on large texts and supports non-blocking receivers. |
| `src/wl_window.c` | Inverted `_glfwGetClipboardStringWayland` check order | Returns `_glfw.wl.clipboardString` immediately when `_glfw.wl.selectionSource` is active. |

---

## 5. Verification & Standalone Test Suite

A standalone C test program [`test_clipboard.c`](file:///home/lk/quil/glfw-wayland-clipboard/test_clipboard.c) and [`Makefile`](file:///home/lk/quil/glfw-wayland-clipboard/Makefile) are provided in this directory.

### Running the Test
```bash
cd glfw-wayland-clipboard
make test
```

### Expected Output
```text
============================================================
  GLFW Wayland Clipboard Verification & Regression Test
============================================================
[1] Testing in-process clipboard set and get...
    -> Successfully read back copied string: "Testing Wayland Clipboard UTF-8: éàñ ✓"
[2] Testing pipe transfer and non-blocking write resilience...
    -> Successfully streamed 131072 bytes through non-blocking pipe without stalling.
[3] Testing supported MIME types negotiation...
    -> MIME type 'text/plain;charset=utf-8': ACCEPTED
    -> MIME type 'text/plain': ACCEPTED
    -> MIME type 'UTF8_STRING': ACCEPTED
    -> MIME type 'TEXT': ACCEPTED
    -> MIME type 'STRING': ACCEPTED

>>> ALL WAYLAND CLIPBOARD TESTS PASSED SUCCESSFULLY! <<<
```

---

## 6. How to Submit This Patch to Upstream GLFW

1. **Fork GLFW on GitHub:** https://github.com/glfw/glfw
2. **Apply the patch:**
   ```bash
   git clone https://github.com/glfw/glfw.git
   cd glfw
   git am /path/to/glfw-wayland-clipboard/0001-Wayland-Fix-clipboard-hang-MIME-type-negotiation-and.patch
   ```
3. **Push to your fork and create a Pull Request:**
   - Base branch: `master`
   - PR Title: `Wayland: Fix clipboard hang, MIME type negotiation, and pipe stalls`
   - PR Description: You can directly paste the text from Section 1 and Section 2 of this README.
