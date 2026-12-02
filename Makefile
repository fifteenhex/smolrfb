MAKEFLAGS += --no-builtin-rules

# Make sure we know where to get nolibc
ifndef NOLIBCDIR
$(error Please pass NOLIBCDIR with the path to your copy of nolibc (tools/include/nolibc/ in the linux source))
endif

# Upstream nolibc has no sockets, nolibc-extensions carries them
ifndef NOLIBCEXTDIR
$(error Please pass NOLIBCEXTDIR with the path to your copy of nolibc-extensions)
endif

# The fake card smolrfb_fakedrm serves lives in the fakedrm repo. Only
# those targets need it, so `make check-audio` works without.
FAKEDRM_GOALS=$(if $(MAKECMDGOALS),$(filter-out check-audio audio clean,$(MAKECMDGOALS)),all)
ifneq ($(FAKEDRM_GOALS),)
ifndef FAKEDRMDIR
$(error Please pass FAKEDRMDIR with the path to your copy of fakedrm)
endif
endif

COPTS=-ggdb \
	-nostdlib \
	-std=c99 \
	-Os \
	-include $(NOLIBCDIR)/nolibc.h \
	-include $(NOLIBCEXTDIR)/include/nolibc-extensions.h \
	-Wl,--hash-style=gnu

PROGS=smolrfb_test smolrfb_selftest smolrfb_fakedrm fakedrm_demo
AUDIOPROGS=smolrfb_audiotb samebytes_new samebytes_old

all: $(PROGS) smolrfb_audiotb samebytes_new

audio: $(AUDIOPROGS)

smolrfb_test: smolrfb_test.c smolrfb.h
	$(CC) $(COPTS) -o $@ $<

smolrfb_selftest: smolrfb_selftest.c
	$(CC) $(COPTS) -o $@ $<

smolrfb_fakedrm: smolrfb_fakedrm.c smolrfb.h $(FAKEDRMDIR)/fakedrm.h
	$(CC) $(COPTS) -I$(FAKEDRMDIR) -o $@ $<

smolrfb_audiotb: smolrfb_audiotb.c smolrfb.h smolrfb_audio.h
	$(CC) $(COPTS) -o $@ $<

samebytes_new: smolrfb_samebytes.c smolrfb.h
	$(CC) $(COPTS) -o $@ $<

# The same server against smolrfb.h as it was before audio, for the
# check that a client without audio sees an unchanged byte stream
SAMEBYTES_BASE?=edfd2d6
samebytes_old: smolrfb_samebytes.c
	rm -rf samebytes_old.d && mkdir samebytes_old.d
	git show $(SAMEBYTES_BASE):smolrfb.h > samebytes_old.d/smolrfb.h
	cp smolrfb_samebytes.c samebytes_old.d/
	$(CC) $(COPTS) -o $@ samebytes_old.d/smolrfb_samebytes.c
	rm -rf samebytes_old.d

# fakedrm's demo app, something for the check to run
fakedrm_demo: $(FAKEDRMDIR)/fakedrm_demo.c
	$(CC) $(COPTS) -o $@ $<

# Out of the way of any real VNC display on 590x
CHECKPORT?=15900
CHECKPORT_FAKEDRM?=15901
CHECKPORT_AUDIO?=15910

.PHONY: check
check: $(PROGS)
	@./smolrfb_test $(CHECKPORT) & pid=$$!; \
	trap 'kill $$pid' EXIT; \
	sleep 1; \
	./smolrfb_selftest $(CHECKPORT)
	@./smolrfb_fakedrm $(CHECKPORT_FAKEDRM) ./fakedrm_demo & pid=$$!; \
	trap 'kill $$pid' EXIT; \
	sleep 1; \
	./smolrfb_selftest $(CHECKPORT_FAKEDRM)

# Real time, about 35 seconds: see smolrfb_audiocheck.sh
.PHONY: check-audio
check-audio: $(AUDIOPROGS)
	@./smolrfb_audiocheck.sh . $(CHECKPORT_AUDIO)

.PHONY: clean
clean:
	rm -rf $(PROGS) $(AUDIOPROGS) samebytes_old.d
