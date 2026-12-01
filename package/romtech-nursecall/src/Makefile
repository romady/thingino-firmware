CC ?= gcc
CFLAGS ?= -O2
LDLIBS ?= -lpthread -ldl -lm

TP := third_party
SPEEX := $(TP)/speexdsp/libspeexdsp
WRTC := $(TP)/webrtc/webrtc

SPEEX_SRC := $(addprefix $(SPEEX)/,buffer.c fftwrap.c filterbank.c kiss_fft.c kiss_fftr.c mdf.c preprocess.c resample.c)
WRTC_SRC := \
	$(WRTC)/modules/audio_processing/aec/aec_core.c \
	$(WRTC)/modules/audio_processing/aec/aec_rdft.c \
	$(WRTC)/modules/audio_processing/aec/aec_resampler.c \
	$(WRTC)/modules/audio_processing/aec/echo_cancellation.c \
	$(WRTC)/modules/audio_processing/utility/delay_estimator.c \
	$(WRTC)/modules/audio_processing/utility/delay_estimator_wrapper.c \
	$(WRTC)/modules/audio_processing/ns/noise_suppression.c \
	$(WRTC)/modules/audio_processing/ns/ns_core.c \
	$(WRTC)/common_audio/ring_buffer.c \
	$(WRTC)/common_audio/fft4g.c \
	$(WRTC)/common_audio/signal_processing/randomization_functions.c
G722_SRC := $(TP)/libg722/g722_encode.c $(TP)/libg722/g722_decode.c

SPEEX_OBJ := $(SPEEX_SRC:.c=.o)
WRTC_OBJ := $(WRTC_SRC:.c=.o)
G722_OBJ := $(G722_SRC:.c=.o)

$(SPEEX_OBJ): override CPPFLAGS += -DHAVE_CONFIG_H -I$(SPEEX) -I$(TP)/speexdsp/include
$(WRTC_OBJ): override CPPFLAGS += -DWEBRTC_POSIX -DNDEBUG -I$(TP)/webrtc
$(WRTC_OBJ): override CFLAGS += -std=gnu99
$(G722_OBJ): override CPPFLAGS += -I$(TP)/libg722

sip_call: sip_call.c audio_imp.c $(SPEEX_OBJ) $(WRTC_OBJ) $(G722_OBJ)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DUSE_IMP -I$(TP)/speexdsp/include -I$(TP)/libg722 \
		-o $@ sip_call.c $(SPEEX_OBJ) $(WRTC_OBJ) $(G722_OBJ) $(LDFLAGS) $(LDLIBS)

clean:
	rm -f sip_call $(SPEEX_OBJ) $(WRTC_OBJ) $(G722_OBJ)

.PHONY: clean
