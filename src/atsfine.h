#ifndef ATSFINE_H
#define ATSFINE_H

/* ATS (auto scan) station finding on the receiver's own FFT bins.
 * OpenWebRX, the dongle and SpyServer often have many more bins than the screen
 * has pixels (Bedford's airband: 16384 bins over 10 MHz = 0.6 kHz each, against
 * 15.6 kHz per pixel), so ATS places stations from these instead of the pixels.
 * Called from the receiver threads with the bins of the current view (the same
 * window and start / span in kHz the waterfall line is made from); add is a level
 * offset applied to every bin. Does nothing while ATS is off. Defined in main.c. */
void ats_fine_feed(const float *db, int n, double start_khz, double span_khz, float add);

#endif
