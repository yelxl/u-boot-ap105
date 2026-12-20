#
# Makefile for the uIP web failsafe server
#

include $(TOPDIR)/config.mk

# Suppress warnings when building with size optimization
CFLAGS += -fno-strict-aliasing

LIB   = libhttpd.a
OBJS  = uip.o \
	uip_arch.o \
	uip_arp.o \
	httpd.o \
	fs.o

all:	$(LIB)

$(LIB):	$(OBJS)
	$(AR) crv $@ $(OBJS)

fsdata.c:	vendors/makefsdatac $(wildcard vendors/general/*)
		bash vendors/makefsdatac general

#########################################################################

.depend:	Makefile fsdata.c $(OBJS:.o=.c)
		$(CC) -M $(CFLAGS) $(OBJS:.o=.c) > $@

sinclude .depend

#########################################################################
