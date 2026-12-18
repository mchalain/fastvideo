package = fastvideo
version = 1.3

include scripts.mk

export FASTVIDEO_SOURCES?=$(srcdir)/src
subdir-y+=src
subdir-y+=utils
subdir-y+=data
