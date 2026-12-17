CXXFLAGS ?= -O2
all: hyprshadow.so
hyprshadow.so: src/main.cpp
	$(CXX) -shared -fPIC --no-gnu-unique $(CXXFLAGS) -std=c++2b -Wall -Wextra -Wno-unused-parameter \
		src/main.cpp -o $@ `pkg-config --cflags pixman-1 libdrm hyprland pangocairo libinput libudev wayland-server xkbcommon`
clean:
	rm -f hyprshadow.so
.PHONY: all clean
