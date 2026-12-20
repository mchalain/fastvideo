lib-y+=fastsdvb
fastsdvb_SOURCES+=sdvb.c
fastsdvb_LIBS+=dl
fastsdvb_LIBS+=fastvideo
fastsdvb_LIBRARY-$(HAVE_JANSSON)+=jansson
