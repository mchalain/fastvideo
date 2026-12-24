package = fastvideo
version = 1.4

include scripts.mk

export FASTVIDEO_SOURCES?=$(srcdir)/src
subdir-y+=src
subdir-y+=utils
subdir-y+=data
