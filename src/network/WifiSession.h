#pragma once

class Gfx;

// Lifetime of a Wi-Fi file-transfer visit. Frees ScratchHeap while Wi-Fi/mDNS
// is active and restarts on exit to return to Home with a clean heap.
namespace WifiSession {

// Free the reader scratch reservation. Call once when entering the Wi-Fi flow.
void begin();

// Disconnect STA and reboot. setup() reserves scratch from a clean heap
// and lands on Home. Does not return.
[[noreturn]] void end(Gfx& gfx);

}  // namespace WifiSession
