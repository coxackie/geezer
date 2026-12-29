CC ?= cc
PKG_CONFIG ?= pkg-config
GLIB_COMPILE_RESOURCES ?= glib-compile-resources
PREFIX ?= /usr/local
BUILD ?= build
RUNNER ?=
VERSION = 0.1.3
APP_ID := io.github.coxackie.Geezer
PACKAGES = gtk4 libadwaita-1 gio-2.0 gstreamer-1.0 gstreamer-base-1.0 libcurl libcrypto libpng libjpeg libcjson libxml-2.0
CPPFLAGS += -Isrc $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
CPPFLAGS += -DGDK_VERSION_MIN_REQUIRED=GDK_VERSION_4_18 -DGDK_VERSION_MAX_ALLOWED=GDK_VERSION_4_18
CPPFLAGS += -DADW_VERSION_MIN_REQUIRED=ADW_VERSION_1_7 -DADW_VERSION_MAX_ALLOWED=ADW_VERSION_1_7
CFLAGS ?= -O2 -g
CFLAGS += -std=c23 -Wall -Wextra -Wpedantic -Werror=implicit-function-declaration -fno-common -ffunction-sections -fdata-sections
LDFLAGS += -Wl,--gc-sections
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES)) -lm -pthread
CORE = src/config.c src/session.c src/model.c src/catalogue.c src/navigation.c src/service.c src/crypto.c src/stream.c src/player.c src/listening.c src/controller.c src/mpris.c src/json.c
ARTWORK = src/artwork.c src/artwork_store.c src/artwork_fetch.c src/artwork_export.c
SOURCES = $(CORE) $(ARTWORK) src/lyrics.c src/lyrics_ui.c src/caption.c src/control_hint.c src/pane_handle.c src/pane_sizing.c src/equaliser_response.c src/equaliser_ui.c src/accounts.c src/preferences.c src/application.c src/main.c
OBJECTS = $(SOURCES:%.c=$(BUILD)/%.o) $(BUILD)/resources.o
TEST_NAMES = test_config test_session test_json test_service test_catalogue test_stream test_player test_listening test_mpris test_artwork_fetch test_artwork_store test_artwork_export test_artwork test_navigation test_controller test_gui
TESTS = $(TEST_NAMES:%=$(BUILD)/%)
# Test executables compile several translation units in one invocation. Track
# project/fixture headers explicitly; a single compiler dependency file would
# otherwise only retain the last translation unit's includes.
TEST_HEADERS = $(wildcard src/*.h tests/*.h)

.PHONY: all deps check-dev check check-core check-gui check-release test-binaries install clean dist arch-source
all: $(BUILD)/geezer

deps:
	$(PKG_CONFIG) --print-errors --exists 'gtk4 >= 4.18' 'libadwaita-1 >= 1.7' 'gstreamer-1.0 >= 1.24' 'libcjson >= 1.7.19' $(PACKAGES)

$(OBJECTS) $(TESTS): Makefile | deps
$(TESTS): $(TEST_HEADERS)

$(BUILD)/geezer: $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/resources.c: data/geezer.gresource.xml data/window.ui data/preferences.ui data/style.css $(wildcard data/icons/scalable/actions/*.svg)
	@mkdir -p $(@D)
	$(GLIB_COMPILE_RESOURCES) --sourcedir=data --generate-source --c-name=geezer --target=$@ $<

$(BUILD)/resources.o: $(BUILD)/resources.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

$(BUILD)/test_config: tests/test_config.c src/config.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_session: tests/test_session.c src/session.c src/model.c src/navigation.c src/json.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_json: tests/test_json.c src/json.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -Wl,--wrap=g_mutex_lock -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_service: tests/test_service.c src/service.c src/lyrics.c src/model.c src/config.c src/crypto.c src/json.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_navigation: tests/test_navigation.c src/navigation.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_catalogue: tests/test_catalogue.c src/catalogue.c src/model.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_stream: tests/test_stream.c src/stream.c src/crypto.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_player: tests/test_player.c src/player.c src/equaliser_response.c src/stream.c src/crypto.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_listening: tests/test_listening.c src/listening.c src/service.c src/model.c src/config.c src/crypto.c src/json.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_mpris: tests/test_mpris.c src/mpris.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_artwork_fetch: tests/test_artwork_fetch.c src/artwork_fetch.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_artwork_store: tests/test_artwork_store.c src/artwork_store.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_artwork_export: tests/test_artwork_export.c src/artwork_export.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_artwork: tests/test_artwork.c $(ARTWORK) src/model.c
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_controller: tests/test_controller.c $(CORE)
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

$(BUILD)/test_gui: tests/test_gui.c $(filter-out src/main.c,$(SOURCES)) $(BUILD)/resources.o
	@mkdir -p $(@D)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGEEZER_TESTING $(LDFLAGS) -Wl,--wrap=fsync \
		-Wl,--wrap=g_application_send_notification,--wrap=g_application_withdraw_notification \
		-Wl,--wrap=g_notification_set_default_action,--wrap=g_notification_add_button \
		-o $@ $(filter %.c %.o,$^) $(LDLIBS)

test-binaries: $(TESTS)

check-dev: $(BUILD)/geezer $(BUILD)/test_config $(BUILD)/test_catalogue $(BUILD)/test_navigation $(BUILD)/test_player
	$(RUNNER) $(BUILD)/geezer --version
	$(RUNNER) $(BUILD)/test_config
	$(RUNNER) $(BUILD)/test_catalogue
	$(RUNNER) $(BUILD)/test_navigation
	$(RUNNER) $(BUILD)/test_player -p /player/transport

check-core: test-binaries
	@set -eu; for test in $(filter-out $(BUILD)/test_gui,$(TESTS)); do $(RUNNER) "$$test"; done

check: check-core
	$(RUNNER) $(BUILD)/test_gui

check-gui: $(BUILD)/test_gui
	GEEZER_REQUIRE_DISPLAY=1 $(RUNNER) $(BUILD)/test_gui

# A virtual seat can outlive a test window. Start a new compositor and bus for
# each input case, including the keyboard-enabled version of the accent test.
INPUT_CASES = /gui/album-row-availability/hover /gui/local-find/sidebar-keyboard \
	/gui/local-find/home-album-keyboard /gui/local-find/search-artist-keyboard \
	/gui/local-find/pending-global-focus /gui/search/suggestion-actions \
	/gui/search/suggestion-play /gui/queue/find-keyboard /gui/player-title/copy-link \
	/gui/preferences/equaliser/scroll-input /gui/preferences/accent-color

check-release: check-core
	@set -eu; \
	private_gui() ( \
	  unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET; \
	  XDG_RUNTIME_DIR=$$(mktemp -d); export XDG_RUNTIME_DIR; \
	  trap 'rm -rf -- "$$XDG_RUNTIME_DIR"' EXIT; \
	  GIO_USE_VFS=local GSETTINGS_BACKEND=memory dbus-run-session --config-file=tests/gui-session.conf -- \
	    mutter --wayland --headless --no-x11 --virtual-monitor 1920x1080 --wayland-display geezer-check -- \
	    env WAYLAND_DISPLAY=geezer-check GDK_BACKEND=wayland GTK_A11Y=test GEEZER_REQUIRE_DISPLAY=1 "$$@"; \
	); \
	private_gui GEEZER_TEST_PRIVATE_MUTTER=0 $(RUNNER) $(BUILD)/test_gui -s /gui/preferences/accent-color; \
	for path in $(INPUT_CASES); do \
	  private_gui GEEZER_TEST_PRIVATE_MUTTER=1 $(RUNNER) $(BUILD)/test_gui -p "$$path"; \
	done

install: $(BUILD)/geezer
	install -Dm755 $(BUILD)/geezer $(DESTDIR)$(PREFIX)/bin/geezer
	install -Dm644 -t $(DESTDIR)$(PREFIX)/share/applications data/$(APP_ID).desktop
	install -Dm644 data/geezer.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/$(APP_ID).svg
	install -Dm644 data/geezer-symbolic.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/symbolic/apps/$(APP_ID)-symbolic.svg
	install -Dm644 -t $(DESTDIR)$(PREFIX)/share/metainfo data/$(APP_ID).metainfo.xml
	install -d $(DESTDIR)$(PREFIX)/share/dbus-1/services
	sed 's|@BINDIR@|$(PREFIX)/bin|g' data/$(APP_ID).service.in > $(DESTDIR)$(PREFIX)/share/dbus-1/services/$(APP_ID).service
	chmod 644 $(DESTDIR)$(PREFIX)/share/dbus-1/services/$(APP_ID).service

clean:
	rm -rf $(BUILD)

DIST_DIR ?= $(BUILD)
DIST_FILE = geezer-$(VERSION).tar.gz
# Package only public documentation, even when building outside a Git checkout.
DIST_DOCS = AGENTS.md README.md CONTRIBUTING.md CHANGELOG.md packaging/README.md \
	docs/ARCHITECTURE.md docs/GUIDE.md docs/MULTI-ACCOUNT.md docs/ROADMAP.md \
	docs/TESTING.md docs/VALIDATION.md \
	docs/screenshots/albums.png docs/screenshots/artist.png docs/screenshots/lyrics.png

dist:
	@set -eu; mkdir -p $(DIST_DIR); \
	temporary=$$(mktemp -d $(DIST_DIR)/.dist.XXXXXX); \
	trap 'rm -rf "$$temporary"' EXIT HUP INT TERM; \
	find $(DIST_DOCS) LICENSE Makefile .gitignore src tests data \
	  -type f -print0 > "$$temporary/unsorted"; \
	LC_ALL=C sort -z "$$temporary/unsorted" > "$$temporary/files"; \
	tar --format=gnu --mtime=@0 --owner=0 --group=0 --numeric-owner --mode=0644 \
	  --transform='s,^,geezer-$(VERSION)/,' --null --verbatim-files-from --no-recursion \
	  -cf "$$temporary/source.tar" -T "$$temporary/files"; \
	gzip -n -9 -c "$$temporary/source.tar" > "$$temporary/source.tar.gz"; \
	mv "$$temporary/source.tar.gz" $(DIST_DIR)/$(DIST_FILE); \
	sha256sum $(DIST_DIR)/$(DIST_FILE)

# Render the three native recipes against the same release asset, not a GitHub snapshot.
PKGREL = 1
.PHONY: package-inputs
package-inputs: dist
	@set -eu; export LC_ALL=C; \
	out="$(BUILD)/packaging"; \
	epoch=$${SOURCE_DATE_EPOCH:-$$(git --no-pager log -1 --format=%ct)}; \
	rpm_date=$$(date -u -d "@$$epoch" '+%a %b %d %Y'); \
	deb_date=$$(date -u -d "@$$epoch" -R); \
	hash=$$(sha256sum < "$(DIST_DIR)/$(DIST_FILE)"); hash=$${hash%% *}; \
	mkdir -p "$$out/arch" "$$out/fedora" "$$out/debian"; \
	printf '%s  %s\n' "$$hash" '$(DIST_FILE)' > "$$out/source.sha256"; \
	render() { sed -e 's/@VERSION@/$(VERSION)/g' -e 's/@PKGREL@/$(PKGREL)/g' \
	  -e "s/@SHA256@/$$hash/g" -e "s/@RPM_DATE@/$$rpm_date/g" -e "s/@DEB_DATE@/$$deb_date/g" "$$1" > "$$2"; }; \
	render packaging/arch/PKGBUILD.in "$$out/arch/PKGBUILD"; \
	render packaging/fedora/geezer.spec.in "$$out/fedora/geezer.spec"; \
	render packaging/debian/changelog.in "$$out/debian/changelog"; \
	install -m644 packaging/debian/control packaging/debian/copyright "$$out/debian/"; \
	install -m755 packaging/debian/rules "$$out/debian/"

ARCH_RELEASE = packaging/arch/local/release
arch-source:
	@test -f $(ARCH_RELEASE)/PKGBUILD || { echo 'Missing local Arch release PKGBUILD' >&2; exit 1; }
	$(MAKE) dist DIST_DIR=$(ARCH_RELEASE)
	@set -eu; checksum=$$(sha256sum < $(ARCH_RELEASE)/$(DIST_FILE)); \
	checksum=$${checksum%% *}; \
	sed "s/^sha256sums=.*/sha256sums=('$$checksum')/" $(ARCH_RELEASE)/PKGBUILD > $(ARCH_RELEASE)/PKGBUILD.tmp; \
	mv $(ARCH_RELEASE)/PKGBUILD.tmp $(ARCH_RELEASE)/PKGBUILD; \
	echo 'Updated PKGBUILD source checksum'

-include $(OBJECTS:.o=.d)
