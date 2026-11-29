include $(top_srcdir)/build/modmake.rulesam
MODNAME=mod_handoff_takeover

mod_LTLIBRARIES = mod_handoff_takeover.la
mod_handoff_takeover_la_SOURCES = mod_handoff_takeover.c \
	mod_handoff_takeover.h \
	ht_template.c ht_template.h \
	ht_config.c ht_config.h \
	ht_sql.c ht_sql.h \
	ht_history.c ht_history.h \
	ht_claim.c ht_claim.h \
	ht_recover.c ht_recover.h \
	ht_recovery_recover.c ht_recovery_recover.h \
	ht_sessions.c ht_sessions.h \
	ht_ports.c ht_ports.h \
	ht_purge.c ht_purge.h \
	ht_esl.c ht_esl.h \
	ht_api.c ht_api.h \
	../../../../libs/esl/src/esl.c \
	../../../../libs/esl/src/esl_event.c \
	../../../../libs/esl/src/esl_threadmutex.c \
	../../../../libs/esl/src/esl_config.c \
	../../../../libs/esl/src/esl_buffer.c \
	../../../../libs/esl/src/esl_json.c \
	../../../../libs/esl/src/cJSON.c \
	../../../../libs/esl/src/cJSON_Utils.c

# -std=gnu99: zstr/strdup and designated initializers; FreeSWITCH's -Werror
# may flag pedantic/format-truncation on newer gcc, relax those two only
# (same as mod_handoff_cluster).
# The ESL client is compiled into the module (like mod_hash/mod_esl), so the
# module does not depend on mod_esl or an external libesl.
mod_handoff_takeover_la_CFLAGS  = $(AM_CFLAGS) -std=gnu99 -D_GNU_SOURCE \
	-Wno-error=pedantic -Wno-error=format-truncation \
	-I. -I$(switch_srcdir)/libs/esl/src/include
mod_handoff_takeover_la_LIBADD  = $(switch_builddir)/libfreeswitch.la
mod_handoff_takeover_la_LDFLAGS = -avoid-version -module -no-undefined -shared

# The configuration file carries the metadata rewrite policy (spec v2 13):
# it is installed into autoload_configs and read directly by the module
# (switch_xml_parse_file, not switch_xml_open_cfg).
EXTRA_DIST = conf/handoff_takeover.conf.xml build.sh

confdir=$(sysconfdir)/freeswitch/autoload_configs

install-data-local:
	$(INSTALL) -d $(DESTDIR)$(confdir)
	$(INSTALL) -m 644 $(srcdir)/conf/handoff_takeover.conf.xml $(DESTDIR)$(confdir)
