PKGS = gtk+-3.0 ayatana-appindicator3-0.1 libsoup-3.0 json-glib-1.0
CXX = g++
CXXFLAGS = -std=c++17 $(shell pkg-config --cflags $(PKGS))
LDFLAGS = $(shell pkg-config --libs $(PKGS))
SOURCES = app.cpp app_settings.cpp settings_store.cpp transcribe.cpp audio_pipeline.cpp input_client.cpp tray_ui.cpp notification_ui.cpp
TARGET = mywhisper-gtk

.DEFAULT_GOAL := help

.PHONY: help build start restart

help:
	@echo "Targets:"
	@echo "  build  Build $(TARGET)"
	@echo "  start  Start $(TARGET) in background (detached)"
	@echo "  restart  Restart $(TARGET) without rebuilding"
	@echo "  help   Show this help"

build:
	$(CXX) -std=c++17 input_helper.cpp $(shell pkg-config --cflags --libs gio-2.0 libudev) -o mywhisper-input-helper
	$(CXX) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) -o $(TARGET)

start:
	nohup ./$(TARGET) >/dev/null 2>&1 &

restart:
	-pkill -x '$(TARGET)'
	nohup ./$(TARGET) >/dev/null 2>&1 &
