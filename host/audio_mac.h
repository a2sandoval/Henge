#ifndef HENGEVM_AUDIO_MAC_H
#define HENGEVM_AUDIO_MAC_H

#include "virtio_snd.h"

/* Play the guest's virtio-snd output on the Mac's default output device. */
void hv_audio_attach(HvVirtioSnd *d);
/* Stops and disposes the output and capture units, waiting for callbacks to finish. */
void hv_audio_detach(void);
/* Rebuilds active output/capture AudioUnits after a host audio route change or interruption. */
void hv_audio_reconfigure(void);

#endif
