// license:BSD-3-Clause
// copyright-holders:Substring
/***************************************************************************

    libretro.cpp - runs a libretro core as an emulated system

    The core runs one retro_run per emulated frame, so GroovyMAME's
    switchres, frame delay and vsync handling apply to it like to any
    other system.

    Software rendered cores hand a CPU framebuffer to retro_video_refresh.
    Hardware rendered OpenGL cores get an OpenGL context of their own
    (libretro_gl.cpp) and their frame is read back in the same frame, so
    both kinds work with every video backend, including kmsraw and
    MiSTer, and no context is shared with the MAME renderer. Vulkan and
    Direct3D cores aren't supported yet, nor hardware rendering on
    macOS.

    Usage:
      groovymame libretro -L genesis_plus_gx -cart sonic.md

    -L (-libretro_core) accepts a full path, a file name or a core name,
    the last two being searched in libretropath. A core name gets the
    platform suffix appended (genesis_plus_gx -> genesis_plus_gx_libretro.so).
    The content is loaded from the cartridge slot (-cart), like for other
    consoles, so it can also be picked from the file manager.

    Directories:
      -libretropath           search path for the cores
      -libretro_system_directory
                              system directory given to the core (BIOS)
      -libretro_gl_device     GPU rendering hardware rendered cores, as a
                              DRM render node (/dev/dri/renderD128)
      -libretro_gl_readback   auto, persistent, pbo or direct, to compare
                              the readback methods (timings with -verbose)
      -cfg_directory          core options, in libretro/<core name>.opt
                              (RetroArch format: key = "value"), written
                              when they are changed in the Core Options
                              menu; <system directory>/<core name>.opt is
                              also read, before it. Input mapping of the
                              core (Input (this system)) in
                              libretro/<core name>.cfg
      -nvram_directory        save directory given to the core, battery
                              save RAM (libretro/<content>.srm) and real
                              time clock (libretro/<content>.rtc)

    The screen is reconfigured to the geometry and refresh rate reported
    by the core. Inputs are RetroPads with a left analog stick (as many as
    MAME has players). libretro_kbd adds a full keyboard; a core that reads
    keys restarts on it, cores that only take keyboard events must be
    started on it (see README.md).

***************************************************************************/

#include "emu.h"

#include "drivenum.h"
#include "emuopts.h"
#include "config.h"
#include "fileio.h"
#include "input.h"
#include "runtimeopt.h"
#include "screen.h"
#include "speaker.h"
#include "ui/uimain.h"

#include "imagedev/cartrom.h"

#include "corestr.h"
#include "path.h"
#include "unzip.h"
#include "xmlfile.h"

#include "modules/lib/osdlib.h"

#include "libretro/libretro.h"
#include "libretro_gl.h"

#include <algorithm>
#include <charconv>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#include <immintrin.h>
#else
#include <cpuid.h>
#endif
#endif


//**************************************************************************
//  SOUND DEVICE
//**************************************************************************

// queues the samples produced by the core for one frame and feeds them
// to the MAME mixer at the core sample rate
class libretro_sound_device : public device_t, public device_sound_interface
{
public:
	libretro_sound_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock);

	void set_rate(u32 rate);
	void push(const int16_t *data, size_t frames);

protected:
	virtual void device_start() override ATTR_COLD;
	virtual void sound_stream_update(sound_stream &stream) override;

private:
	sound_stream        *m_stream;
	std::vector<int16_t> m_fifo;        // interleaved stereo
	size_t               m_read;
	int16_t              m_last[2];
	u32                  m_rate;
};

DECLARE_DEVICE_TYPE(LIBRETRO_SOUND, libretro_sound_device)
DECLARE_DEVICE_TYPE(LIBRETRO_CART, libretro_cart_device)

libretro_sound_device::libretro_sound_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock)
	: device_t(mconfig, LIBRETRO_SOUND, tag, owner, clock)
	, device_sound_interface(mconfig, *this)
	, m_stream(nullptr)
	, m_read(0)
	, m_last{ 0, 0 }
	, m_rate(48000)
{
}

void libretro_sound_device::device_start()
{
	m_stream = stream_alloc(0, 2, m_rate);
}

void libretro_sound_device::set_rate(u32 rate)
{
	if (!rate || rate == m_rate)
		return;

	m_rate = rate;
	if (m_stream)
		m_stream->set_sample_rate(rate);
}

void libretro_sound_device::push(const int16_t *data, size_t frames)
{
	m_stream->update();
	m_fifo.insert(m_fifo.end(), data, data + frames * 2);

	// keep at most a fifth of a second queued, dropping the oldest samples
	size_t const limit = size_t(m_rate / 5) * 2;
	if (m_fifo.size() - m_read > limit)
		m_read = m_fifo.size() - limit;
}

void libretro_sound_device::sound_stream_update(sound_stream &stream)
{
	for (int i = 0; i < stream.samples(); i++)
	{
		// hold the last sample on underrun to avoid clicks
		if (m_read + 2 <= m_fifo.size())
		{
			m_last[0] = m_fifo[m_read++];
			m_last[1] = m_fifo[m_read++];
		}
		stream.put_int(0, i, m_last[0], 32768);
		stream.put_int(1, i, m_last[1], 32768);
	}

	if (m_read >= m_fifo.size() / 2)
	{
		m_fifo.erase(m_fifo.begin(), m_fifo.begin() + m_read);
		m_read = 0;
	}
}

DEFINE_DEVICE_TYPE(LIBRETRO_SOUND, libretro_sound_device, "libretro_sound", "libretro core audio")


//**************************************************************************
//  CARTRIDGE SLOT
//**************************************************************************

// holds the content for the core: the file stays open and is handed to
// the core when it starts, as a path or in memory depending on the core
class libretro_cart_device : public device_t, public device_cartrom_image_interface
{
public:
	libretro_cart_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock)
		: device_t(mconfig, LIBRETRO_CART, tag, owner, clock)
		, device_cartrom_image_interface(mconfig, *this)
		, m_extensions("bin")
	{
	}

	// the extensions supported by the core, as reported by it ("md|bin")
	void set_extensions(const char *extensions)
	{
		if (extensions && *extensions)
		{
			m_extensions = extensions;
			std::replace(m_extensions.begin(), m_extensions.end(), '|', ',');
		}
	}

	virtual bool is_reset_on_load() const noexcept override { return true; }
	virtual const char *file_extensions() const noexcept override { return m_extensions.c_str(); }

	// MAME skips hashing the whole image for CHDs only: the hash is for
	// software lists, and reading a 2.7 GB PS2 ISO took 13 seconds
	virtual bool image_is_chd_type() const noexcept override { return true; }

protected:
	virtual void device_start() override ATTR_COLD { }

private:
	std::string m_extensions;
};

DEFINE_DEVICE_TYPE(LIBRETRO_CART, libretro_cart_device, "libretro_cart", "libretro content")


namespace {

//**************************************************************************
//  CONSTANTS
//**************************************************************************

constexpr unsigned MAX_PADS = MAX_PLAYERS;


//**************************************************************************
//  HELPERS
//**************************************************************************

// keys of the disc control entries of the Core Options menu
char const DISC_CATEGORY[] = "groovymame_disc";
char const DISC_TRAY[] = "groovymame_disc_tray";
char const DISC_INDEX[] = "groovymame_disc_index";

// devices plugged in each port, from the list of the core
char const CONTROLLER_CATEGORY[] = "groovymame_controllers";
char const CONTROLLER_PORT[] = "groovymame_port";      // followed by the port number

// extensions reported by cores are like "md|bin|zip"
bool accepts_extension(const char *extensions, const std::string &extension)
{
	return extensions && !extension.empty() && (std::string("|") + strmakelower(extensions) + "|").find("|" + extension + "|") != std::string::npos;
}

// keys of the emulated keyboard of libretro_kbd, one input field each, in
// this order over the KEY ports (US layout). Scroll Lock is left to MAME,
// it toggles the UI controls
struct retro_key_info
{
	unsigned    retrok;
	input_code  code;
	char32_t    ch;         // character, or 0
	char32_t    shifted;    // with shift, or 0
	const char *name;
};

const retro_key_info RETRO_KEYS[] =
{
	{ RETROK_a, KEYCODE_A, 'a', 'A', "A" }, { RETROK_b, KEYCODE_B, 'b', 'B', "B" }, { RETROK_c, KEYCODE_C, 'c', 'C', "C" },
	{ RETROK_d, KEYCODE_D, 'd', 'D', "D" }, { RETROK_e, KEYCODE_E, 'e', 'E', "E" }, { RETROK_f, KEYCODE_F, 'f', 'F', "F" },
	{ RETROK_g, KEYCODE_G, 'g', 'G', "G" }, { RETROK_h, KEYCODE_H, 'h', 'H', "H" }, { RETROK_i, KEYCODE_I, 'i', 'I', "I" },
	{ RETROK_j, KEYCODE_J, 'j', 'J', "J" }, { RETROK_k, KEYCODE_K, 'k', 'K', "K" }, { RETROK_l, KEYCODE_L, 'l', 'L', "L" },
	{ RETROK_m, KEYCODE_M, 'm', 'M', "M" }, { RETROK_n, KEYCODE_N, 'n', 'N', "N" }, { RETROK_o, KEYCODE_O, 'o', 'O', "O" },
	{ RETROK_p, KEYCODE_P, 'p', 'P', "P" }, { RETROK_q, KEYCODE_Q, 'q', 'Q', "Q" }, { RETROK_r, KEYCODE_R, 'r', 'R', "R" },
	{ RETROK_s, KEYCODE_S, 's', 'S', "S" }, { RETROK_t, KEYCODE_T, 't', 'T', "T" }, { RETROK_u, KEYCODE_U, 'u', 'U', "U" },
	{ RETROK_v, KEYCODE_V, 'v', 'V', "V" }, { RETROK_w, KEYCODE_W, 'w', 'W', "W" }, { RETROK_x, KEYCODE_X, 'x', 'X', "X" },
	{ RETROK_y, KEYCODE_Y, 'y', 'Y', "Y" }, { RETROK_z, KEYCODE_Z, 'z', 'Z', "Z" },
	{ RETROK_1, KEYCODE_1, '1', '!', "1" }, { RETROK_2, KEYCODE_2, '2', '@', "2" }, { RETROK_3, KEYCODE_3, '3', '#', "3" },
	{ RETROK_4, KEYCODE_4, '4', '$', "4" }, { RETROK_5, KEYCODE_5, '5', '%', "5" }, { RETROK_6, KEYCODE_6, '6', '^', "6" },
	{ RETROK_7, KEYCODE_7, '7', '&', "7" }, { RETROK_8, KEYCODE_8, '8', '*', "8" }, { RETROK_9, KEYCODE_9, '9', '(', "9" },
	{ RETROK_0, KEYCODE_0, '0', ')', "0" },
	{ RETROK_MINUS, KEYCODE_MINUS, '-', '_', "-" }, { RETROK_EQUALS, KEYCODE_EQUALS, '=', '+', "=" },
	{ RETROK_LEFTBRACKET, KEYCODE_OPENBRACE, '[', '{', "[" }, { RETROK_RIGHTBRACKET, KEYCODE_CLOSEBRACE, ']', '}', "]" },
	{ RETROK_BACKSLASH, KEYCODE_BACKSLASH, '\\', '|', "\\" }, { RETROK_SEMICOLON, KEYCODE_COLON, ';', ':', ";" },
	{ RETROK_QUOTE, KEYCODE_QUOTE, '\'', '"', "'" }, { RETROK_BACKQUOTE, KEYCODE_TILDE, '`', '~', "`" },
	{ RETROK_COMMA, KEYCODE_COMMA, ',', '<', "," }, { RETROK_PERIOD, KEYCODE_STOP, '.', '>', "." },
	{ RETROK_SLASH, KEYCODE_SLASH, '/', '?', "/" }, { RETROK_OEM_102, KEYCODE_BACKSLASH2, '<', '>', "< > (ISO)" },
	{ RETROK_RETURN, KEYCODE_ENTER, 13, 0, "Return" }, { RETROK_TAB, KEYCODE_TAB, 9, 0, "Tab" },
	{ RETROK_BACKSPACE, KEYCODE_BACKSPACE, 8, 0, "Backspace" }, { RETROK_ESCAPE, KEYCODE_ESC, 27, 0, "Esc" },
	{ RETROK_SPACE, KEYCODE_SPACE, ' ', 0, "Space" }, { RETROK_DELETE, KEYCODE_DEL, 127, 0, "Delete" },
	{ RETROK_INSERT, KEYCODE_INSERT, 0, 0, "Insert" }, { RETROK_HOME, KEYCODE_HOME, 0, 0, "Home" },
	{ RETROK_END, KEYCODE_END, 0, 0, "End" }, { RETROK_PAGEUP, KEYCODE_PGUP, 0, 0, "Page Up" },
	{ RETROK_PAGEDOWN, KEYCODE_PGDN, 0, 0, "Page Down" },
	{ RETROK_UP, KEYCODE_UP, 0, 0, "Up" }, { RETROK_DOWN, KEYCODE_DOWN, 0, 0, "Down" },
	{ RETROK_LEFT, KEYCODE_LEFT, 0, 0, "Left" }, { RETROK_RIGHT, KEYCODE_RIGHT, 0, 0, "Right" },
	{ RETROK_F1, KEYCODE_F1, 0, 0, "F1" }, { RETROK_F2, KEYCODE_F2, 0, 0, "F2" }, { RETROK_F3, KEYCODE_F3, 0, 0, "F3" },
	{ RETROK_F4, KEYCODE_F4, 0, 0, "F4" }, { RETROK_F5, KEYCODE_F5, 0, 0, "F5" }, { RETROK_F6, KEYCODE_F6, 0, 0, "F6" },
	{ RETROK_F7, KEYCODE_F7, 0, 0, "F7" }, { RETROK_F8, KEYCODE_F8, 0, 0, "F8" }, { RETROK_F9, KEYCODE_F9, 0, 0, "F9" },
	{ RETROK_F10, KEYCODE_F10, 0, 0, "F10" }, { RETROK_F11, KEYCODE_F11, 0, 0, "F11" }, { RETROK_F12, KEYCODE_F12, 0, 0, "F12" },
	{ RETROK_F13, KEYCODE_F13, 0, 0, "F13" }, { RETROK_F14, KEYCODE_F14, 0, 0, "F14" }, { RETROK_F15, KEYCODE_F15, 0, 0, "F15" },
	{ RETROK_PAUSE, KEYCODE_PAUSE, 0, 0, "Pause" }, { RETROK_PRINT, KEYCODE_PRTSCR, 0, 0, "Print Screen" },
	{ RETROK_MENU, KEYCODE_MENU, 0, 0, "Menu" },
	{ RETROK_CAPSLOCK, KEYCODE_CAPSLOCK, 0, 0, "Caps Lock" }, { RETROK_NUMLOCK, KEYCODE_NUMLOCK, 0, 0, "Num Lock" },
	{ RETROK_LSHIFT, KEYCODE_LSHIFT, UCHAR_SHIFT_1, 0, "Left Shift" }, { RETROK_RSHIFT, KEYCODE_RSHIFT, UCHAR_SHIFT_1, 0, "Right Shift" },
	{ RETROK_LCTRL, KEYCODE_LCONTROL, UCHAR_SHIFT_2, 0, "Left Ctrl" }, { RETROK_RCTRL, KEYCODE_RCONTROL, UCHAR_SHIFT_2, 0, "Right Ctrl" },
	{ RETROK_LALT, KEYCODE_LALT, 0, 0, "Left Alt" }, { RETROK_RALT, KEYCODE_RALT, 0, 0, "Right Alt" },
	{ RETROK_LSUPER, KEYCODE_LWIN, 0, 0, "Left Super" }, { RETROK_RSUPER, KEYCODE_RWIN, 0, 0, "Right Super" },
	{ RETROK_KP0, KEYCODE_0_PAD, '0', 0, "Keypad 0" }, { RETROK_KP1, KEYCODE_1_PAD, '1', 0, "Keypad 1" },
	{ RETROK_KP2, KEYCODE_2_PAD, '2', 0, "Keypad 2" }, { RETROK_KP3, KEYCODE_3_PAD, '3', 0, "Keypad 3" },
	{ RETROK_KP4, KEYCODE_4_PAD, '4', 0, "Keypad 4" }, { RETROK_KP5, KEYCODE_5_PAD, '5', 0, "Keypad 5" },
	{ RETROK_KP6, KEYCODE_6_PAD, '6', 0, "Keypad 6" }, { RETROK_KP7, KEYCODE_7_PAD, '7', 0, "Keypad 7" },
	{ RETROK_KP8, KEYCODE_8_PAD, '8', 0, "Keypad 8" }, { RETROK_KP9, KEYCODE_9_PAD, '9', 0, "Keypad 9" },
	{ RETROK_KP_PERIOD, KEYCODE_DEL_PAD, '.', 0, "Keypad ." }, { RETROK_KP_DIVIDE, KEYCODE_SLASH_PAD, '/', 0, "Keypad /" },
	{ RETROK_KP_MULTIPLY, KEYCODE_ASTERISK, '*', 0, "Keypad *" }, { RETROK_KP_MINUS, KEYCODE_MINUS_PAD, '-', 0, "Keypad -" },
	{ RETROK_KP_PLUS, KEYCODE_PLUS_PAD, '+', 0, "Keypad +" }, { RETROK_KP_ENTER, KEYCODE_ENTER_PAD, 13, 0, "Keypad Enter" },
	{ RETROK_KP_EQUALS, KEYCODE_EQUALS_PAD, '=', 0, "Keypad =" },
};

constexpr unsigned KEY_PORTS = (std::size(RETRO_KEYS) + 31) / 32;


//**************************************************************************
//  DRIVER STATE
//**************************************************************************

class libretro_state : public driver_device, public runtime_option_provider
{
public:
	libretro_state(const machine_config &mconfig, device_type type, const char *tag)
		: driver_device(mconfig, type, tag)
		, m_screen(*this, "screen")
		, m_sound(*this, "retro_audio")
		, m_cart(*this, "cartslot")
		, m_pads(*this, "PAD%u", 1U)
		, m_stick_x(*this, "STICKX%u", 1U)
		, m_stick_y(*this, "STICKY%u", 1U)
		, m_gun_x(*this, "GUNX%u", 1U)
		, m_gun_y(*this, "GUNY%u", 1U)
		, m_keys(*this, "KEY%u", 0U)
	{
	}

	void libretro(machine_config &config) ATTR_COLD;

protected:
	virtual void machine_start() override ATTR_COLD;
	virtual void machine_reset() override ATTR_COLD;

private:
	// entry points of the core
	struct core_api
	{
		void     (*init)();
		void     (*deinit)();
		unsigned (*api_version)();
		void     (*get_system_info)(retro_system_info *);
		void     (*get_system_av_info)(retro_system_av_info *);
		void     (*set_environment)(retro_environment_t);
		void     (*set_video_refresh)(retro_video_refresh_t);
		void     (*set_audio_sample)(retro_audio_sample_t);
		void     (*set_audio_sample_batch)(retro_audio_sample_batch_t);
		void     (*set_input_poll)(retro_input_poll_t);
		void     (*set_input_state)(retro_input_state_t);
		void     (*set_controller_port_device)(unsigned, unsigned);
		void     (*reset)();
		void     (*run)();
		size_t   (*serialize_size)();
		bool     (*serialize)(void *, size_t);
		bool     (*unserialize)(const void *, size_t);
		bool     (*load_game)(const retro_game_info *);
		void     (*unload_game)();
		void *   (*get_memory_data)(unsigned);
		size_t   (*get_memory_size)(unsigned);
	};

	// libretro callbacks carry no context
	static libretro_state *s_instance;

	static bool env_callback(unsigned cmd, void *data) { return s_instance->environment(cmd, data); }
	static void video_callback(const void *data, unsigned width, unsigned height, size_t pitch) { s_instance->video_refresh(data, width, height, pitch); }
	static uintptr_t hw_framebuffer_callback() { return s_instance->m_gl ? s_instance->m_gl->framebuffer() : 0; }
	static retro_proc_address_t hw_proc_address_callback(const char *symbol) { return s_instance->m_gl ? s_instance->m_gl->proc_address(symbol) : nullptr; }
	static void audio_callback(int16_t left, int16_t right) { int16_t const frame[2] = { left, right }; s_instance->push_audio(frame, 1); }
	static size_t audio_batch_callback(const int16_t *data, size_t frames) { s_instance->push_audio(data, frames); return frames; }
	static void input_poll_callback() { }
	static int16_t input_state_callback(unsigned port, unsigned device, unsigned index, unsigned id) { return s_instance->input_state(port, device, index, id); }
	static void log_callback(retro_log_level level, const char *fmt, ...) ATTR_PRINTF(2, 3);
	static retro_time_t perf_time_usec_callback();
	static uint64_t perf_cpu_features_callback();
	static retro_perf_tick_t perf_counter_callback() { return osd_ticks(); }
	static void perf_register_callback(retro_perf_counter *counter);
	static void perf_start_callback(retro_perf_counter *counter) { counter->call_cnt++; counter->start = osd_ticks(); }
	static void perf_stop_callback(retro_perf_counter *counter) { counter->total += osd_ticks() - counter->start; }
	static void perf_log_callback() { s_instance->log_perf_counters(); }

	bool environment(unsigned cmd, void *data);
	void video_refresh(const void *data, unsigned width, unsigned height, size_t pitch);
	int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id);

	std::string find_core(const std::string &name) const;
	void load_core();
	void load_content();
	bool extract_content(const std::string &archive, const char *extensions, bool need_fullpath);
	bool content_needs_fullpath(bool need_fullpath, const std::string &extension) const;
	void apply_geometry(const retro_game_geometry &geometry);
	void apply_av_info(const retro_system_av_info &info);
	void configure_screen(int width, int height);
	// runtime_option_provider implementation
	virtual std::string runtime_option_owner() const override { return m_core_description; }
	virtual const std::vector<category> &runtime_option_categories() const override;
	virtual const std::vector<option> &runtime_options() const override;
	virtual void set_runtime_option(std::string_view key, std::string_view value) override;
	bool has_discs() const;
	void set_disc_option(std::string_view key, std::string_view value);

	option *find_option(std::string_view key);
	void define_option(const char *key, const char *label, const char *info, const char *category, const retro_core_option_value *values, const char *default_value);
	void define_variables(const retro_variable *variables);
	void apply_option_value(option &opt);
	void parse_options(std::istream &stream);
	void load_options();

	// input mapping per core: what is set in Input (this system) belongs to
	// the core, in libretro/<core name>.cfg
	void input_config_load(config_type cfg_type, config_level cfg_level, util::xml::data_node const *parentnode);
	void input_config_save(config_type cfg_type, util::xml::data_node *parentnode);
	std::string input_config_name() const { return std::string("libretro" PATH_SEPARATOR) + m_library_name + ".cfg"; }
	void save_options();
	void load_memory(unsigned id, const char *extension);
	void save_memory(unsigned id, const char *extension);
	void machine_exit();
	void state_presave();
	void state_postload();

	void push_audio(const int16_t *data, size_t frames) { m_audio_frames += frames; m_sound->push(data, frames); }
	void vblank(int state);
	u32 screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect);

	required_device<screen_device> m_screen;
	required_device<libretro_sound_device> m_sound;
	required_device<libretro_cart_device> m_cart;
	required_ioport_array<MAX_PADS> m_pads;
	required_ioport_array<MAX_PADS> m_stick_x;
	required_ioport_array<MAX_PADS> m_stick_y;
	required_ioport_array<MAX_PADS> m_gun_x;
	required_ioport_array<MAX_PADS> m_gun_y;
	optional_ioport_array<KEY_PORTS> m_keys;  // libretro_kbd only

	osd::dynamic_module::ptr m_module;
	core_api                 m_api;
	bool                     m_loaded = false;
	bool                     m_started = false;

	std::string              m_core_path;
	std::string              m_content_name;
	std::string              m_system_dir;
	std::string              m_save_dir;
	std::string              m_library_name;
	std::string              m_core_description;       // name and version
	std::vector<u8>          m_content;
	std::string              m_temp_content;           // file extracted from an archive, deleted on exit
	std::string              m_info_path, m_info_archive, m_info_file, m_info_dir, m_info_ext;
	retro_game_info_ext      m_game_info_ext = { };    // for GET_GAME_INFO_EXT, when there's content
	bool                     m_support_no_game = false;
	std::map<std::string, bool> m_fullpath_overrides;  // need_fullpath per extension, from the core

	retro_pixel_format       m_pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
	bitmap_rgb32             m_frame;
	const bitmap_rgb32      *m_display = nullptr;      // frame to show, software or read back

	// hardware rendering
	bool                     m_hw_requested = false;
	retro_hw_render_callback m_hw = { };
	std::unique_ptr<libretro_gl> m_gl;
	int                      m_width = 0;
	int                      m_height = 0;
	double                   m_fps = 60.0;

	// frame pacing on the emulated time, measured by the audio produced
	double                   m_audio_per_frame = 0.0;  // audio frames per emulated frame
	double                   m_audio_ahead = 0.0;      // produced beyond the frames shown
	u64                      m_audio_frames = 0;
	unsigned                 m_paced_frames = 0;
	unsigned                 m_skipped_runs = 0;

	// keyboard: read by the core, or sent as events to its callback
	bool has_keyboard() const { return m_keys[0].found(); }
	bool key_pressed(unsigned key) const { return BIT(m_keys[key / 32]->read(), key % 32); }
	void want_keyboard();
	void name_inputs(const retro_input_descriptor *descriptors);
	void send_key_events();
	std::vector<int>         m_key_index;              // RETRO_KEYS index of each RETROK code, or -1
	retro_keyboard_event_t   m_key_event = nullptr;
	u32                      m_key_state[KEY_PORTS] = { };
	bool                     m_caps_lock = false;
	bool                     m_num_lock = false;
	std::string              m_next_system;            // restart as this system

	// time between two retro_run, for cores that ask for it
	retro_frame_time_callback m_frame_time = { };
	attotime                 m_last_run_time = attotime::never;

	// performance counters of the core, logged with -verbose on exit
	std::vector<retro_perf_counter *> m_perf_counters;
	void log_perf_counters();

	std::vector<category>    m_option_categories;
	std::vector<option>      m_options;
	std::map<std::string, std::string> m_option_values;  // chosen by the user, from files or the menu
	bool                     m_options_updated = false;
	retro_core_options_update_display_callback_t m_update_display = nullptr;

	// disc control: shown as a category of the Core Options menu, read from
	// the core each time so it follows save states and the core's own changes
	retro_disk_control_ext_callback m_disk = { };
	mutable std::vector<category> m_menu_categories;

	// devices of each port: offered by the core, chosen by the user
	std::vector<std::vector<std::pair<std::string, unsigned> > > m_port_types;
	unsigned                 m_port_device[MAX_PADS] = { };
	void set_port_device(unsigned port, unsigned device);
	mutable std::vector<option> m_menu_options;

	std::vector<u8>          m_state;
};

libretro_state *libretro_state::s_instance = nullptr;


//**************************************************************************
//  CORE LOADING
//**************************************************************************

// -L accepts a path, a file name or a core name searched in libretropath
std::string libretro_state::find_core(const std::string &name) const
{
	if (name.find_first_of("/\\") != std::string::npos)
		return name;

#if defined(_WIN32)
	char const *const suffix = "_libretro.dll";
#elif defined(__APPLE__)
	char const *const suffix = "_libretro.dylib";
#else
	char const *const suffix = "_libretro.so";
#endif

	std::vector<std::string> candidates{ name };
	if (!name.ends_with(suffix))
		candidates.emplace_back(name + suffix);

	path_iterator path(machine().options().libretro_path());
	std::string dir;
	while (path.next(dir))
	{
		for (const std::string &candidate : candidates)
		{
			std::string const full = dir.empty() ? candidate : dir + PATH_SEPARATOR + candidate;
			if (osd_stat(full))
				return full;
		}
	}

	throw emu_fatalerror("libretro: core %s not found in libretropath (%s)\n", name, machine().options().libretro_path());
}

void libretro_state::load_core()
{
	m_core_path = find_core(m_core_path);
	osd_printf_verbose("libretro: loading core %s\n", m_core_path);
	m_module = osd::dynamic_module::open({ m_core_path });

#define BIND(member, symbol) \
	m_api.member = m_module->bind<decltype(m_api.member)>(symbol); \
	if (!m_api.member) \
		throw emu_fatalerror("libretro: %s is not a libretro core (missing %s)\n", m_core_path, symbol);

	BIND(init,                       "retro_init")
	BIND(deinit,                     "retro_deinit")
	BIND(api_version,                "retro_api_version")
	BIND(get_system_info,            "retro_get_system_info")
	BIND(get_system_av_info,         "retro_get_system_av_info")
	BIND(set_environment,            "retro_set_environment")
	BIND(set_video_refresh,          "retro_set_video_refresh")
	BIND(set_audio_sample,           "retro_set_audio_sample")
	BIND(set_audio_sample_batch,     "retro_set_audio_sample_batch")
	BIND(set_input_poll,             "retro_set_input_poll")
	BIND(set_input_state,            "retro_set_input_state")
	BIND(set_controller_port_device, "retro_set_controller_port_device")
	BIND(reset,                      "retro_reset")
	BIND(run,                        "retro_run")
	BIND(serialize_size,             "retro_serialize_size")
	BIND(serialize,                  "retro_serialize")
	BIND(unserialize,                "retro_unserialize")
	BIND(load_game,                  "retro_load_game")
	BIND(unload_game,                "retro_unload_game")
	BIND(get_memory_data,            "retro_get_memory_data")
	BIND(get_memory_size,            "retro_get_memory_size")
#undef BIND

	if (m_api.api_version() != RETRO_API_VERSION)
		throw emu_fatalerror("libretro: %s uses API version %u, %u expected\n", m_core_path, m_api.api_version(), RETRO_API_VERSION);
}


//**************************************************************************
//  CONTENT
//**************************************************************************

void libretro_state::load_content()
{
	retro_system_info info = { };
	m_api.get_system_info(&info);
	m_library_name = info.library_name ? info.library_name : "libretro";
	osd_printf_info("libretro: %s %s\n", m_library_name, info.library_version ? info.library_version : "");

	// shown in the system information and the Core Options menu
	m_core_description = m_library_name;
	if (info.library_version && *info.library_version)
		m_core_description.append(" ").append(info.library_version);

	// core options are known by now, apply the user settings
	load_options();
	m_cart->set_extensions(info.valid_extensions);

	if (!m_cart->exists())
	{
		if (!m_support_no_game)
			throw emu_fatalerror("libretro: %s needs content, use -cart\n", m_library_name);

		m_content_name = m_library_name;
		if (!m_api.load_game(nullptr))
			throw emu_fatalerror("libretro: %s failed to start without content\n", m_library_name);
		return;
	}

	// the file given with -cart may be an archive: cores that don't open
	// archives themselves get the first file of it they accept, like RetroArch
	// does, in memory or extracted to a temporary file if they need a path
	std::string const source = machine().options().image_option(m_cart->instance_name()).value();
	std::string const extension = strmakelower(core_filename_extract_extension(source, true));
	bool const archive = (extension == "zip") || (extension == "7z");
	bool const core_opens_archive = info.block_extract || accepts_extension(info.valid_extensions, extension);

	std::string path;
	bool need_fullpath = content_needs_fullpath(info.need_fullpath, extension);
	if (archive && !core_opens_archive)
	{
		need_fullpath = extract_content(source, info.valid_extensions, info.need_fullpath);
		path = need_fullpath ? m_temp_content : source + "#" + m_content_name;
		m_info_archive = source;
		m_info_file = m_content_name;

		// named after the archive, not the file inside, like RetroArch does:
		// pack.zip gives pack.srm, so save files can be shared with it
		m_content_name = std::string(core_filename_extract_base(source, true));
	}
	else if (archive)
	{
		path = source;
		m_content_name = std::string(core_filename_extract_base(source, true));
		if (!need_fullpath)
		{
			std::ifstream file(source, std::ios::binary);
			m_content.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
		}
	}
	else
	{
		path = m_cart->filename();
		m_content_name = m_cart->basename_noext();
		if (!need_fullpath)
		{
			m_content.resize(m_cart->length());
			m_cart->fseek(0, SEEK_SET);
			if (m_cart->fread(m_content.data(), m_content.size()) != m_content.size())
				throw emu_fatalerror("libretro: can't read %s\n", path);
		}
	}

	retro_game_info game = { };
	game.path = path.c_str();
	if (!need_fullpath)
	{
		game.data = m_content.data();
		game.size = m_content.size();
	}

	// the same, with the archive details
	m_info_path = path;
	m_info_dir = std::filesystem::path(m_info_archive.empty() ? path : m_info_archive).parent_path().string();
	m_info_ext = strmakelower(core_filename_extract_extension(m_info_file.empty() ? path : m_info_file, true));
	m_game_info_ext.full_path = m_info_path.c_str();
	m_game_info_ext.archive_path = m_info_archive.empty() ? nullptr : m_info_archive.c_str();
	m_game_info_ext.archive_file = m_info_file.empty() ? nullptr : m_info_file.c_str();
	m_game_info_ext.dir = m_info_dir.c_str();
	m_game_info_ext.name = m_content_name.c_str();
	m_game_info_ext.ext = m_info_ext.c_str();
	m_game_info_ext.data = game.data;
	m_game_info_ext.size = game.size;
	m_game_info_ext.file_in_archive = !m_info_archive.empty();

	if (!m_api.load_game(&game))
		throw emu_fatalerror("libretro: %s failed to load %s\n", m_library_name, path);
}

// the core may ask for a path or the data depending on the extension
bool libretro_state::content_needs_fullpath(bool need_fullpath, const std::string &extension) const
{
	auto const found = m_fullpath_overrides.find(extension);
	return (found != m_fullpath_overrides.end()) ? found->second : need_fullpath;
}

// m_content_name gets the name of the extracted file, returns true when it's
// extracted to a temporary file for a core that needs a path
bool libretro_state::extract_content(const std::string &archive, const char *extensions, bool need_fullpath)
{
	util::archive_file::ptr file;
	std::error_condition const err = (strmakelower(core_filename_extract_extension(archive, true)) == "7z") ? util::archive_file::open_7z(archive, file) : util::archive_file::open_zip(archive, file);
	if (err || !file)
		throw emu_fatalerror("libretro: can't open %s\n", archive);

	int found = -1;
	for (int i = file->first_file(); i >= 0 && found < 0; i = file->next_file())
	{
		if (!file->current_is_directory() && (!extensions || !*extensions || accepts_extension(extensions, strmakelower(core_filename_extract_extension(file->current_name(), true)))))
			found = i;
	}
	if (found < 0)
		throw emu_fatalerror("libretro: no file %s accepts in %s\n", m_library_name, archive);

	m_content_name = std::string(core_filename_extract_base(file->current_name()));
	bool const to_file = content_needs_fullpath(need_fullpath, strmakelower(core_filename_extract_extension(m_content_name, true)));
	m_content.resize(file->current_uncompressed_length());
	if (file->decompress(m_content.data(), m_content.size()))
		throw emu_fatalerror("libretro: can't extract %s from %s\n", m_content_name, archive);

	if (to_file)
	{
		std::error_code ec;
		std::filesystem::path const dir = std::filesystem::temp_directory_path(ec) / "groovymame-libretro";
		std::filesystem::create_directories(dir, ec);
		m_temp_content = (dir / m_content_name).string();
		std::ofstream out(m_temp_content, std::ios::binary);
		out.write(reinterpret_cast<const char *>(m_content.data()), m_content.size());
		if (!out)
			throw emu_fatalerror("libretro: can't write %s\n", m_temp_content);
		m_content.clear();
	}
	return to_file;
}


//**************************************************************************
//  INPUT MAPPING PER CORE
//**************************************************************************

namespace {

char const *const SEQ_TYPE_NAMES[] = { "standard", "decrement", "increment" };

} // anonymous namespace

// applied last, after default.cfg and libretro.cfg: the inputs the core
// file doesn't mention go back to the general mapping of Input (general)
void libretro_state::input_config_load(config_type cfg_type, config_level cfg_level, util::xml::data_node const *parentnode)
{
	if (cfg_type != config_type::FINAL || m_library_name.empty())
		return;

	util::xml::file::ptr root;
	emu_file file(machine().options().cfg_directory(), OPEN_FLAG_READ);
	if (!file.open(input_config_name()))
		root = util::xml::file::read(file, nullptr);
	util::xml::data_node const *const corenode = root ? root->get_child("libretro_input") : nullptr;

	for (auto &port : machine().ioport().ports())
	{
		for (ioport_field &field : port.second->fields())
		{
			ioport_field::user_settings settings;
			field.get_user_settings(settings);
			for (input_seq &seq : settings.seq)
				seq.set_default();
			for (std::string &cfg : settings.cfg)
				cfg.clear();
			settings.sensitivity = field.sensitivity();
			settings.delta = field.delta();
			settings.centerdelta = field.centerdelta();
			settings.reverse = field.analog_reverse();
			settings.toggle = field.toggle();

			for (util::xml::data_node const *node = corenode ? corenode->get_child("port") : nullptr; node; node = node->get_next_sibling("port"))
			{
				if (strcmp(node->get_attribute_string("tag", ""), port.first.c_str()) || (node->get_attribute_int("mask", 0) != field.mask()))
					continue;

				for (util::xml::data_node const *seqnode = node->get_child("newseq"); seqnode; seqnode = seqnode->get_next_sibling("newseq"))
				{
					char const *const type = seqnode->get_attribute_string("type", "");
					for (int i = 0; i < SEQ_TYPE_TOTAL; i++)
						if (!strcmp(type, SEQ_TYPE_NAMES[i]))
							machine().input().seq_from_tokens(settings.seq[i], seqnode->get_value() ? seqnode->get_value() : "");
				}
				settings.sensitivity = node->get_attribute_int("sensitivity", settings.sensitivity);
				settings.delta = node->get_attribute_int("delta", settings.delta);
				settings.centerdelta = node->get_attribute_int("centerdelta", settings.centerdelta);
				settings.reverse = node->get_attribute_int("reverse", settings.reverse);
				settings.toggle = node->get_attribute_int("toggle", settings.toggle);
			}
			field.set_user_settings(settings);
		}
	}
	// devices are given to the core once the game is loaded, like RetroArch does
	for (util::xml::data_node const *node = corenode ? corenode->get_child("device") : nullptr; node; node = node->get_next_sibling("device"))
	{
		int const port = node->get_attribute_int("port", 0);
		if (port >= 1 && port <= int(MAX_PADS))
			set_port_device(port - 1, node->get_attribute_int("id", RETRO_DEVICE_JOYPAD));
	}
	if (corenode)
		osd_printf_verbose("libretro: input mapping read from %s\n", file.fullpath());
}

// written after libretro.cfg, with what differs from the general mapping
void libretro_state::input_config_save(config_type cfg_type, util::xml::data_node *parentnode)
{
	if (cfg_type != config_type::FINAL || m_library_name.empty())
		return;

	util::xml::file::ptr const root(util::xml::file::create());
	util::xml::data_node *const corenode = root->add_child("libretro_input", nullptr);
	corenode->set_attribute("core", m_library_name.c_str());
	bool changed = false;

	for (auto &port : machine().ioport().ports())
	{
		for (ioport_field &field : port.second->fields())
		{
			ioport_field::user_settings settings;
			field.get_user_settings(settings);
			util::xml::data_node *node = nullptr;
			auto const port_node = [&] ()
			{
				if (!node)
				{
					node = corenode->add_child("port", nullptr);
					node->set_attribute("tag", port.first.c_str());
					node->set_attribute_int("mask", field.mask());
				}
				return node;
			};

			for (int i = 0; i < SEQ_TYPE_TOTAL; i++)
				if (field.seq(input_seq_type(i)) != field.defseq(input_seq_type(i)))
					port_node()->add_child("newseq", machine().input().seq_to_tokens(settings.seq[i]).c_str())->set_attribute("type", SEQ_TYPE_NAMES[i]);
			if (field.is_analog())
			{
				if (settings.sensitivity != field.sensitivity())
					port_node()->set_attribute_int("sensitivity", settings.sensitivity);
				if (settings.delta != field.delta())
					port_node()->set_attribute_int("delta", settings.delta);
				if (settings.centerdelta != field.centerdelta())
					port_node()->set_attribute_int("centerdelta", settings.centerdelta);
				if (settings.reverse != field.analog_reverse())
					port_node()->set_attribute_int("reverse", settings.reverse);
			}
			else if (settings.toggle != field.toggle())
			{
				port_node()->set_attribute_int("toggle", settings.toggle);
			}
			changed = changed || node;
		}
	}

	for (unsigned port = 0; port < MAX_PADS; port++)
	{
		if (m_port_device[port] != RETRO_DEVICE_JOYPAD)
		{
			util::xml::data_node *const node = corenode->add_child("device", nullptr);
			node->set_attribute_int("port", port + 1);
			node->set_attribute_int("id", m_port_device[port]);
			changed = true;
		}
	}

	// nothing changed for this core: no file
	if (!changed)
	{
		std::error_code ec;
		std::filesystem::remove(std::string(machine().options().cfg_directory()) + PATH_SEPARATOR + input_config_name(), ec);
		return;
	}
	emu_file file(machine().options().cfg_directory(), OPEN_FLAG_WRITE | OPEN_FLAG_CREATE | OPEN_FLAG_CREATE_PATHS | OPEN_FLAG_NO_BOM);
	if (file.open(input_config_name()))
	{
		osd_printf_error("libretro: can't save the input mapping in %s\n", machine().options().cfg_directory());
		return;
	}
	root->write(file);
}


//**************************************************************************
//  CORE OPTIONS
//**************************************************************************

runtime_option_provider::option *libretro_state::find_option(std::string_view key)
{
	auto const found = std::find_if(m_options.begin(), m_options.end(), [key] (const option &opt) { return opt.key == key; });
	return (found != m_options.end()) ? &*found : nullptr;
}

// a user value is kept only if the core accepts it
void libretro_state::apply_option_value(option &opt)
{
	auto const found = m_option_values.find(opt.key);
	bool const valid = (found != m_option_values.end()) && (opt.values.empty() || std::any_of(
			opt.values.begin(), opt.values.end(),
			[&found] (const std::pair<std::string, std::string> &value) { return value.first == found->second; }));
	opt.value = valid ? found->second : opt.default_value;
}

void libretro_state::define_option(const char *key, const char *label, const char *info, const char *category, const retro_core_option_value *values, const char *default_value)
{
	if (!key)
		return;

	option opt;
	opt.key = key;
	opt.label = (label && *label) ? label : key;
	opt.info = info ? info : "";
	opt.category = category ? category : "";
	for (int i = 0; values && (i < RETRO_NUM_CORE_OPTION_VALUES_MAX) && values[i].value; i++)
		opt.values.emplace_back(values[i].value, values[i].label ? values[i].label : values[i].value);
	opt.default_value = default_value ? default_value : opt.values.empty() ? "" : opt.values.front().first;
	apply_option_value(opt);

	if (option *const existing = find_option(opt.key))
		*existing = std::move(opt);
	else
		m_options.emplace_back(std::move(opt));
}

// legacy definitions: "Description; default|other|..."
void libretro_state::define_variables(const retro_variable *variables)
{
	for (auto *var = variables; var && var->key; var++)
	{
		std::string const desc = var->value ? var->value : "";
		size_t const split = desc.find("; ");
		if (split == std::string::npos)
			continue;

		std::vector<std::string> names;
		for (size_t start = split + 2; start <= desc.size(); )
		{
			size_t const end = std::min(desc.find('|', start), desc.size());
			names.emplace_back(desc.substr(start, end - start));
			start = end + 1;
		}

		std::vector<retro_core_option_value> values;
		for (const std::string &name : names)
			values.push_back({ name.c_str(), nullptr });
		values.push_back({ nullptr, nullptr });
		define_option(var->key, desc.substr(0, split).c_str(), nullptr, nullptr, values.data(), nullptr);
	}
}

void libretro_state::set_runtime_option(std::string_view key, std::string_view value)
{
	if (key == DISC_TRAY || key == DISC_INDEX)
		return set_disc_option(key, value);
	if (key.starts_with(CONTROLLER_PORT))
	{
		unsigned port = 0, device = 0;
		std::string_view const number = key.substr(std::size(CONTROLLER_PORT) - 1);
		if ((std::from_chars(number.data(), number.data() + number.size(), port).ec == std::errc()) && port
				&& (std::from_chars(value.data(), value.data() + value.size(), device).ec == std::errc()))
			set_port_device(port - 1, device);
		return;
	}

	option *const opt = find_option(key);
	if (!opt || !m_loaded)
		return;

	m_option_values[opt->key] = value;
	apply_option_value(*opt);
	m_options_updated = true;
	save_options();

	// let the core show or hide the options depending on this one
	if (m_update_display)
		m_update_display();
}


//**************************************************************************
//  DISC CONTROL
//**************************************************************************

bool libretro_state::has_discs() const
{
	return m_loaded && m_disk.get_num_images && m_disk.get_image_index && m_disk.set_image_index && m_disk.get_eject_state && m_disk.set_eject_state && (m_disk.get_num_images() > 0);
}

const std::vector<runtime_option_provider::category> &libretro_state::runtime_option_categories() const
{
	m_menu_categories.clear();
	if (has_discs())
		m_menu_categories.push_back({ DISC_CATEGORY, "Disc Control" });
	if (!m_port_types.empty())
		m_menu_categories.push_back({ CONTROLLER_CATEGORY, "Controllers" });
	m_menu_categories.insert(m_menu_categories.end(), m_option_categories.begin(), m_option_categories.end());
	return m_menu_categories;
}

const std::vector<runtime_option_provider::option> &libretro_state::runtime_options() const
{
	m_menu_options.clear();
	if (has_discs())
	{
		option tray;
		tray.key = DISC_TRAY;
		tray.label = "Disc Tray";
		tray.info = "Open the tray to change the disc the way the game expects it";
		tray.category = DISC_CATEGORY;
		tray.values = { { "closed", "Closed" }, { "open", "Open" } };
		tray.default_value = "closed";
		tray.value = m_disk.get_eject_state() ? "open" : "closed";
		m_menu_options.push_back(std::move(tray));

		// labelled by the core, or with the file name of the image; some
		// cores label with the full path (LRPS2), only its file name is shown
		option disc;
		disc.key = DISC_INDEX;
		disc.label = "Disc";
		disc.info = "With the tray closed, it's opened and closed around the change";
		disc.category = DISC_CATEGORY;
		unsigned const count = m_disk.get_num_images();
		for (unsigned i = 0; i < count; i++)
		{
			char text[256] = "";
			std::string label = util::string_format("Disc %u", i + 1);
			if (m_disk.get_image_label && m_disk.get_image_label(i, text, sizeof(text)) && *text)
				label.append(": ").append(core_filename_extract_base(text));
			else if (m_disk.get_image_path && m_disk.get_image_path(i, text, sizeof(text)) && *text)
				label.append(": ").append(core_filename_extract_base(text, true));
			disc.values.emplace_back(std::to_string(i), std::move(label));
		}
		disc.default_value = "0";
		disc.value = std::to_string(m_disk.get_image_index());
		m_menu_options.push_back(std::move(disc));
	}
	// like the Device Type of RetroArch
	for (unsigned port = 0; port < m_port_types.size(); port++)
	{
		option device;
		device.key = util::string_format("%s%u", CONTROLLER_PORT, port + 1);
		device.label = util::string_format("Port %u", port + 1);
		device.info = "Device plugged in this port, saved with the input mapping of the core";
		device.category = CONTROLLER_CATEGORY;
		for (auto const &[desc, id] : m_port_types[port])
			device.values.emplace_back(std::to_string(id), desc);
		device.default_value = std::to_string(RETRO_DEVICE_JOYPAD);
		device.value = std::to_string(m_port_device[port]);
		m_menu_options.push_back(std::move(device));
	}
	m_menu_options.insert(m_menu_options.end(), m_options.begin(), m_options.end());
	return m_menu_options;
}

void libretro_state::set_disc_option(std::string_view key, std::string_view value)
{
	if (!has_discs())
		return;

	// LRPS2 runs pending GPU work of its own while it parks its CPU thread
	// for the change, on the context that is current: it must be its own
	libretro_gl_scope scope(m_gl.get());
	if (key == DISC_TRAY)
	{
		m_disk.set_eject_state(value == "open");
	}
	else
	{
		unsigned index = 0;
		if (std::from_chars(value.data(), value.data() + value.size(), index).ec != std::errc() || index >= m_disk.get_num_images())
			return;

		bool const closed = !m_disk.get_eject_state();
		if (closed)
			m_disk.set_eject_state(true);
		m_disk.set_image_index(index);
		if (closed)
			m_disk.set_eject_state(false);
	}
}


// a keyboard (Dreamcast keyboard of Flycast...) needs libretro_kbd
void libretro_state::set_port_device(unsigned port, unsigned device)
{
	if (port >= MAX_PADS || !m_loaded)
		return;

	m_port_device[port] = device;
	{
		libretro_gl_scope scope(m_gl.get());
		m_api.set_controller_port_device(port, device);
	}
	if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_KEYBOARD)
		want_keyboard();
}


// RetroArch format: key = "value"
void libretro_state::parse_options(std::istream &stream)
{
	std::string line;
	while (std::getline(stream, line))
	{
		size_t const equal = line.find('=');
		if (equal == std::string::npos)
			continue;
		size_t const open = line.find('"', equal);
		size_t const close = line.rfind('"');
		if (open == std::string::npos || close <= open)
			continue;

		std::string key = line.substr(0, equal);
		key.erase(key.find_last_not_of(" \t") + 1);
		key.erase(0, key.find_first_not_of(" \t"));
		m_option_values[key] = line.substr(open + 1, close - open - 1);
	}
}

// <system>/<core name>.opt, then <cfg>/libretro/<core name>.opt
void libretro_state::load_options()
{
	std::ifstream legacy(m_system_dir + PATH_SEPARATOR + m_library_name + ".opt");
	if (legacy)
		parse_options(legacy);

	emu_file file(machine().options().cfg_directory(), OPEN_FLAG_READ);
	if (!file.open(std::string("libretro" PATH_SEPARATOR) + m_library_name + ".opt"))
	{
		std::string contents(file.size(), '\0');
		file.read(contents.data(), contents.size());
		std::istringstream stream(contents);
		parse_options(stream);
		osd_printf_verbose("libretro: core options read from %s\n", file.fullpath());
	}

	for (option &opt : m_options)
		apply_option_value(opt);
	m_options_updated = true;
}

void libretro_state::save_options()
{
	// no BOM: RetroArch and our reader expect the key first on the line
	emu_file file(machine().options().cfg_directory(), OPEN_FLAG_WRITE | OPEN_FLAG_CREATE | OPEN_FLAG_CREATE_PATHS | OPEN_FLAG_NO_BOM);
	if (file.open(std::string("libretro" PATH_SEPARATOR) + m_library_name + ".opt"))
	{
		osd_printf_error("libretro: can't save the core options in %s\n", machine().options().cfg_directory());
		return;
	}

	// options of the core, then values of options it doesn't declare (yet)
	for (const option &opt : m_options)
		file.puts(util::string_format("%s = \"%s\"\n", opt.key, opt.value));
	for (const auto &[key, value] : m_option_values)
		if (!find_option(key))
			file.puts(util::string_format("%s = \"%s\"\n", key, value));
}


//**************************************************************************
//  ENVIRONMENT
//**************************************************************************

void libretro_state::log_callback(retro_log_level level, const char *fmt, ...)
{
	char buffer[2048];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);

	switch (level)
	{
	case RETRO_LOG_ERROR: osd_printf_error("libretro: %s", buffer); break;
	case RETRO_LOG_WARN:  osd_printf_warning("libretro: %s", buffer); break;
	case RETRO_LOG_INFO:  osd_printf_verbose("libretro: %s", buffer); break;
	default:              s_instance->logerror("%s", buffer); break;
	}
}

retro_time_t libretro_state::perf_time_usec_callback()
{
	osd_ticks_t const ticks = osd_ticks();
	osd_ticks_t const per_second = osd_ticks_per_second();
	return retro_time_t(ticks / per_second * 1000000 + ticks % per_second * 1000000 / per_second);
}

// read with the cpuid instruction: __builtin_cpu_supports needs a runtime
// library that clang-cl doesn't link
uint64_t libretro_state::perf_cpu_features_callback()
{
	uint64_t features = 0;
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
	auto const cpuid = [] (unsigned leaf, unsigned subleaf, unsigned regs[4])
	{
#if defined(_MSC_VER) && !defined(__clang__)
		__cpuidex(reinterpret_cast<int *>(regs), leaf, subleaf);
#else
		__cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#endif
	};

	unsigned regs[4];
	cpuid(0, 0, regs);
	unsigned const max_leaf = regs[0];
	cpuid(1, 0, regs);
	unsigned const ecx = regs[2], edx = regs[3];
	if (edx & (1U << 15)) features |= RETRO_SIMD_CMOV;
	if (edx & (1U << 23)) features |= RETRO_SIMD_MMX;
	if (edx & (1U << 25)) features |= RETRO_SIMD_SSE | RETRO_SIMD_MMXEXT;
	if (edx & (1U << 26)) features |= RETRO_SIMD_SSE2;
	if (ecx & (1U << 0))  features |= RETRO_SIMD_SSE3;
	if (ecx & (1U << 9))  features |= RETRO_SIMD_SSSE3;
	if (ecx & (1U << 19)) features |= RETRO_SIMD_SSE4;
	if (ecx & (1U << 20)) features |= RETRO_SIMD_SSE42;
	if (ecx & (1U << 22)) features |= RETRO_SIMD_MOVBE;
	if (ecx & (1U << 23)) features |= RETRO_SIMD_POPCNT;
	if (ecx & (1U << 25)) features |= RETRO_SIMD_AES;

	// AVX also needs the OS to save the YMM registers
	if ((ecx & (1U << 27)) && (ecx & (1U << 28)))
	{
#if defined(_MSC_VER) && !defined(__clang__)
		uint64_t const xcr0 = _xgetbv(0);
#else
		unsigned eax, edx0;
		__asm__ volatile ("xgetbv" : "=a" (eax), "=d" (edx0) : "c" (0));
		uint64_t const xcr0 = eax | (uint64_t(edx0) << 32);
#endif
		if ((xcr0 & 6) == 6)
		{
			features |= RETRO_SIMD_AVX;
			if (max_leaf >= 7)
			{
				cpuid(7, 0, regs);
				if (regs[1] & (1U << 5)) features |= RETRO_SIMD_AVX2;
			}
		}
	}
#elif defined(__aarch64__) || defined(_M_ARM64)
	features |= RETRO_SIMD_NEON | RETRO_SIMD_ASIMD;
#endif
	return features;
}

void libretro_state::perf_register_callback(retro_perf_counter *counter)
{
	if (!counter->registered)
	{
		s_instance->m_perf_counters.push_back(counter);
		counter->registered = true;
	}
}

void libretro_state::log_perf_counters()
{
	for (const retro_perf_counter *counter : m_perf_counters)
	{
		if (counter->call_cnt)
			osd_printf_verbose("libretro: perf %s: %llu calls, %.3f us average\n", counter->ident, (unsigned long long)counter->call_cnt,
					double(counter->total) * 1000000.0 / double(osd_ticks_per_second()) / double(counter->call_cnt));
	}
}

bool libretro_state::environment(unsigned cmd, void *data)
{
	switch (cmd)
	{
	// video
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
	{
		retro_pixel_format const format = *reinterpret_cast<const retro_pixel_format *>(data);
		if (format != RETRO_PIXEL_FORMAT_0RGB1555 && format != RETRO_PIXEL_FORMAT_XRGB8888 && format != RETRO_PIXEL_FORMAT_RGB565)
			return false;
		m_pixel_format = format;
		return true;
	}

	case RETRO_ENVIRONMENT_SET_HW_RENDER:
	{
		auto *hw = reinterpret_cast<retro_hw_render_callback *>(data);
		if (!libretro_gl::supports(hw->context_type))
		{
			osd_printf_error("libretro: the core asks for a hardware rendering context that isn't supported (type %u)\n", unsigned(hw->context_type));
			return false;
		}
		hw->get_current_framebuffer = hw_framebuffer_callback;
		hw->get_proc_address = hw_proc_address_callback;
		m_hw = *hw;
		m_hw_requested = true;
		return true;
	}

	case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
		if (!libretro_gl::supports(RETRO_HW_CONTEXT_OPENGL))
			return false;
		*reinterpret_cast<unsigned *>(data) = RETRO_HW_CONTEXT_OPENGL;
		return true;

	case RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT:
		// the context is never shared with anything else anyway
		return true;

	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
		*reinterpret_cast<bool *>(data) = true;
		return true;

	case RETRO_ENVIRONMENT_GET_OVERSCAN:
		// a CRT shows the overscan area
		*reinterpret_cast<bool *>(data) = true;
		return true;

	case RETRO_ENVIRONMENT_SET_GEOMETRY:
		apply_geometry(*reinterpret_cast<const retro_game_geometry *>(data));
		return true;

	case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
		apply_av_info(*reinterpret_cast<const retro_system_av_info *>(data));
		return true;

	case RETRO_ENVIRONMENT_GET_TARGET_REFRESH_RATE:
		*reinterpret_cast<float *>(data) = float(m_fps);
		return true;

	case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
		*reinterpret_cast<int *>(data) = 3;
		return true;

	case RETRO_ENVIRONMENT_GET_JIT_CAPABLE:
		// dynamic recompilers can run on the desktop systems MAME supports
		*reinterpret_cast<bool *>(data) = true;
		return true;

	case RETRO_ENVIRONMENT_GET_FASTFORWARDING:
		*reinterpret_cast<bool *>(data) = false;
		return true;

	// directories
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
		*reinterpret_cast<const char **>(data) = m_system_dir.c_str();
		return true;

	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		*reinterpret_cast<const char **>(data) = m_save_dir.c_str();
		return true;

	case RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE:
		// the data stays in memory until the core is unloaded, which also
		// covers persistent_data; the first override of an extension wins
		for (auto *entry = reinterpret_cast<const retro_system_content_info_override *>(data); entry && entry->extensions; entry++)
		{
			std::string const extensions = strmakelower(entry->extensions);
			for (size_t start = 0; start <= extensions.size(); )
			{
				size_t const end = std::min(extensions.find('|', start), extensions.size());
				if (end > start)
					m_fullpath_overrides.emplace(extensions.substr(start, end - start), entry->need_fullpath);
				start = end + 1;
			}
		}
		return true;

	case RETRO_ENVIRONMENT_GET_GAME_INFO_EXT:
		if (!m_game_info_ext.full_path)
			return false;
		*reinterpret_cast<const retro_game_info_ext **>(data) = &m_game_info_ext;
		return true;

	case RETRO_ENVIRONMENT_GET_LIBRETRO_PATH:
		*reinterpret_cast<const char **>(data) = m_core_path.c_str();
		return true;

	// input
	case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
		return true;

	case RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS:
		*reinterpret_cast<unsigned *>(data) = MAX_PADS;
		return true;

	case RETRO_ENVIRONMENT_GET_INPUT_DEVICE_CAPABILITIES:
		// what input_state answers to, keep in sync with it
		// the keyboard is announced everywhere: a core that uses it moves to libretro_kbd
		*reinterpret_cast<uint64_t *>(data) = (1U << RETRO_DEVICE_JOYPAD) | (1U << RETRO_DEVICE_ANALOG) | (1U << RETRO_DEVICE_KEYBOARD)
				| (1U << RETRO_DEVICE_LIGHTGUN) | (1U << RETRO_DEVICE_POINTER);
		return true;

	case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
		name_inputs(reinterpret_cast<const retro_input_descriptor *>(data));
		return true;

	case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK:
		// not a reason to move to libretro_kbd: console cores like Flycast
		// register it for an optional keyboard, computer cores read keys
		m_key_event = data ? reinterpret_cast<const retro_keyboard_callback *>(data)->callback : nullptr;
		return true;

	// core options
	// disc control, the ext interface is a superset of the first one
	case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION:
		*reinterpret_cast<unsigned *>(data) = 1;
		return true;

	case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE:
		m_disk = { };
		if (data)
			std::memcpy(&m_disk, data, sizeof(retro_disk_control_callback));
		return true;

	case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE:
		m_disk = data ? *reinterpret_cast<const retro_disk_control_ext_callback *>(data) : retro_disk_control_ext_callback{ };
		return true;

	case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
		*reinterpret_cast<unsigned *>(data) = 2;
		return true;

	case RETRO_ENVIRONMENT_SET_VARIABLES:
		m_options.clear();
		define_variables(reinterpret_cast<const retro_variable *>(data));
		return true;

	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
	{
		auto *def = (cmd == RETRO_ENVIRONMENT_SET_CORE_OPTIONS)
				? reinterpret_cast<const retro_core_option_definition *>(data)
				: reinterpret_cast<const retro_core_options_intl *>(data)->us;
		m_options.clear();
		m_option_categories.clear();
		for ( ; def && def->key; def++)
			define_option(def->key, def->desc, def->info, nullptr, def->values, def->default_value);
		return true;
	}

	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
	{
		auto *options = (cmd == RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2)
				? reinterpret_cast<const retro_core_options_v2 *>(data)
				: reinterpret_cast<const retro_core_options_v2_intl *>(data)->us;
		m_options.clear();
		m_option_categories.clear();
		for (auto *cat = options ? options->categories : nullptr; cat && cat->key; cat++)
			m_option_categories.push_back({ cat->key, cat->desc ? cat->desc : cat->key });
		for (auto *def = options ? options->definitions : nullptr; def && def->key; def++)
		{
			// options shown in a category have shorter descriptions
			bool const categorized = def->category_key && *def->category_key;
			define_option(
					def->key,
					(categorized && def->desc_categorized) ? def->desc_categorized : def->desc,
					(categorized && def->info_categorized) ? def->info_categorized : def->info,
					def->category_key,
					def->values,
					def->default_value);
		}
		return true;
	}

	case RETRO_ENVIRONMENT_GET_VARIABLE:
	{
		auto *var = reinterpret_cast<retro_variable *>(data);
		if (option *const opt = find_option(var->key))
		{
			var->value = opt->value.c_str();
			return true;
		}
		auto const found = m_option_values.find(var->key);
		if (found == m_option_values.end())
			return false;
		var->value = found->second.c_str();
		return true;
	}

	case RETRO_ENVIRONMENT_SET_VARIABLE:
	{
		// the core changes one of its own options, NULL asks if supported
		auto *var = reinterpret_cast<const retro_variable *>(data);
		if (!var)
			return true;

		option *const opt = (var->key && var->value && *var->value) ? find_option(var->key) : nullptr;
		if (!opt || (!opt->values.empty() && std::none_of(opt->values.begin(), opt->values.end(), [var] (const auto &v) { return v.first == var->value; })))
			return false;

		m_option_values[opt->key] = var->value;
		apply_option_value(*opt);
		m_options_updated = true;

		// the file name is only known once the core is identified
		if (!m_library_name.empty())
			save_options();
		return true;
	}

	case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
		*reinterpret_cast<bool *>(data) = std::exchange(m_options_updated, false);
		return true;

	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
	{
		auto *display = reinterpret_cast<const retro_core_option_display *>(data);
		if (option *const opt = display ? find_option(display->key) : nullptr)
			opt->visible = display->visible;
		return true;
	}

	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK:
	{
		auto *callback = reinterpret_cast<const retro_core_options_update_display_callback *>(data);
		m_update_display = callback ? callback->callback : nullptr;
		return true;
	}

	// miscellaneous
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
		reinterpret_cast<retro_log_callback *>(data)->log = log_callback;
		return true;

	case RETRO_ENVIRONMENT_GET_PERF_INTERFACE:
	{
		auto &perf = *reinterpret_cast<retro_perf_callback *>(data);
		perf.get_time_usec = perf_time_usec_callback;
		perf.get_cpu_features = perf_cpu_features_callback;
		perf.get_perf_counter = perf_counter_callback;
		perf.perf_register = perf_register_callback;
		perf.perf_start = perf_start_callback;
		perf.perf_stop = perf_stop_callback;
		perf.perf_log = perf_log_callback;
		return true;
	}

	case RETRO_ENVIRONMENT_GET_USERNAME:
		// no user name: the core uses its default one
		*reinterpret_cast<const char **>(data) = nullptr;
		return true;

	case RETRO_ENVIRONMENT_GET_LANGUAGE:
		*reinterpret_cast<unsigned *>(data) = RETRO_LANGUAGE_ENGLISH;
		return true;

	case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
		m_support_no_game = *reinterpret_cast<const bool *>(data);
		return true;

	case RETRO_ENVIRONMENT_SET_MESSAGE:
		machine().popmessage("%s", reinterpret_cast<const retro_message *>(data)->msg);
		return true;

	case RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION:
		*reinterpret_cast<unsigned *>(data) = 1;
		return true;

	case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
	{
		// every type is shown as a plain notification, as the spec allows
		auto const *msg = reinterpret_cast<const retro_message_ext *>(data);
		if (msg->target != RETRO_MESSAGE_TARGET_OSD)
			log_callback(msg->level, "%s\n", msg->msg);
		if (msg->target != RETRO_MESSAGE_TARGET_LOG)
			machine().ui().popup_time(std::max(1U, (msg->duration + 999) / 1000), "%s", msg->msg);
		return true;
	}

	case RETRO_ENVIRONMENT_GET_THROTTLE_STATE:
	{
		// the speed MAME aims at, from -speed and the throttle rate
		auto &state = *reinterpret_cast<retro_throttle_state *>(data);
		video_manager &video = machine().video();
		float const speed = (video.speed_factor() ? video.speed_factor() / 1000.0f : 1.0f) * video.throttle_rate();
		state.rate = 0;
		if (machine().paused())
			state.mode = RETRO_THROTTLE_FRAME_STEPPING;
		else if (video.fastforward())
			state.mode = RETRO_THROTTLE_FAST_FORWARD;
		else if (!video.throttled())
			state.mode = RETRO_THROTTLE_UNBLOCKED;
		else
		{
			state.mode = (speed > 1.0f) ? RETRO_THROTTLE_FAST_FORWARD : (speed < 1.0f) ? RETRO_THROTTLE_SLOW_MOTION : RETRO_THROTTLE_NONE;
			state.rate = m_fps * speed;
		}
		return true;
	}

	case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK:
		m_frame_time = *reinterpret_cast<const retro_frame_time_callback *>(data);
		return true;

	case RETRO_ENVIRONMENT_SHUTDOWN:
		machine().schedule_exit();
		return true;

	case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
		m_port_types.clear();
		for (auto *info = reinterpret_cast<const retro_controller_info *>(data); info && info->types && m_port_types.size() < MAX_PADS; info++)
		{
			auto &types = m_port_types.emplace_back();
			for (unsigned i = 0; i < info->num_types; i++)
				types.emplace_back(info->types[i].desc ? info->types[i].desc : "?", info->types[i].id);
		}
		return true;

	// informative, nothing to do
	case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
	case RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO:
	case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
	case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
	case RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS:
		return true;

	default:
		logerror("unsupported environment command %u\n", cmd);
		return false;
	}
}


//**************************************************************************
//  VIDEO
//**************************************************************************

void libretro_state::configure_screen(int width, int height)
{
	m_width = width;
	m_height = height;

	// no vertical blanking: the frame produced by retro_run in the VBLANK
	// callback is displayed by the frame update that immediately follows
	m_screen->configure(width, height, rectangle(0, width - 1, 0, height - 1), HZ_TO_ATTOSECONDS(m_fps));
}

void libretro_state::apply_geometry(const retro_game_geometry &geometry)
{
	int const max_width = std::max(geometry.max_width, geometry.base_width);
	int const max_height = std::max(geometry.max_height, geometry.base_height);
	if (max_width > m_frame.width() || max_height > m_frame.height())
		m_frame.resize(std::max(max_width, m_frame.width()), std::max(max_height, m_frame.height()));

	if (m_gl && !m_gl->resize(max_width, max_height))
		osd_printf_error("libretro: can't resize the OpenGL framebuffer: %s\n", m_gl->error());

	if (geometry.base_width && geometry.base_height)
		configure_screen(geometry.base_width, geometry.base_height);
}

void libretro_state::apply_av_info(const retro_system_av_info &info)
{
	if (info.timing.fps > 0.0)
		m_fps = info.timing.fps;
	m_audio_per_frame = (info.timing.sample_rate > 0.0) ? info.timing.sample_rate / m_fps : 0.0;
	m_audio_ahead = 0.0;
	m_sound->set_rate(u32(info.timing.sample_rate + 0.5));
	apply_geometry(info.geometry);
	osd_printf_verbose("libretro: %dx%d %.6f Hz, audio %.1f Hz\n", m_width, m_height, m_fps, info.timing.sample_rate);
}

void libretro_state::video_refresh(const void *data, unsigned width, unsigned height, size_t pitch)
{
	// duplicated frame: keep the previous one
	if (!data || !width || !height)
		return;

	// hardware rendered frame, read back in this frame
	if (data == RETRO_HW_FRAME_BUFFER_VALID)
	{
		if (!m_gl)
			return;
		if (int(width) != m_width || int(height) != m_height)
			configure_screen(width, height);
		m_display = &m_gl->readback(width, height, m_hw.bottom_left_origin);
		return;
	}
	m_display = &m_frame;

	if (int(width) > m_frame.width() || int(height) > m_frame.height())
		m_frame.resize(std::max<int>(width, m_frame.width()), std::max<int>(height, m_frame.height()));

	// follow resolution changes, switchres picks a new mode for them
	if (int(width) != m_width || int(height) != m_height)
		configure_screen(width, height);

	for (unsigned y = 0; y < height; y++)
	{
		u8 const *const src = reinterpret_cast<const u8 *>(data) + y * pitch;
		u32 *const dst = &m_frame.pix(y);
		switch (m_pixel_format)
		{
		case RETRO_PIXEL_FORMAT_XRGB8888:
			for (unsigned x = 0; x < width; x++)
				dst[x] = reinterpret_cast<const u32 *>(src)[x] & 0x00ffffff;
			break;

		case RETRO_PIXEL_FORMAT_RGB565:
			for (unsigned x = 0; x < width; x++)
			{
				u16 const p = reinterpret_cast<const u16 *>(src)[x];
				dst[x] = rgb_t(pal5bit(p >> 11), pal6bit(p >> 5), pal5bit(p));
			}
			break;

		default:
			for (unsigned x = 0; x < width; x++)
			{
				u16 const p = reinterpret_cast<const u16 *>(src)[x];
				dst[x] = rgb_t(pal5bit(p >> 10), pal5bit(p >> 5), pal5bit(p));
			}
			break;
		}
	}
}

void libretro_state::vblank(int state)
{
	if (!state || !m_loaded)
		return;

	if (!m_next_system.empty() && m_next_system != "-")
	{
		machine().schedule_hard_reset();
		return;
	}

	if (++m_paced_frames == 600)
	{
		if (m_skipped_runs)
			osd_printf_verbose("libretro: retro_run skipped %u times over %u frames, the core ran ahead\n", m_skipped_runs, m_paced_frames);
		m_paced_frames = m_skipped_runs = 0;
	}

	// some cores run more than one frame of the emulated system per retro_run,
	// like Flycast when a game renders at 30 fps: RetroArch slows them down by
	// blocking on audio, here retro_run is skipped while the audio they
	// produced shows they're ahead, and the previous frame stays on screen
	if (m_audio_per_frame > 0.0 && m_audio_ahead >= m_audio_per_frame * 0.75)
	{
		m_audio_ahead -= m_audio_per_frame;
		m_skipped_runs++;
		return;
	}

	u64 const before = m_audio_frames;
	{
		libretro_gl_scope scope(m_gl.get());
		send_key_events();
		if (m_frame_time.callback)
		{
			// emulated time, so it follows MAME's speed and save states; the
			// reference when it doesn't move forward (start, state loaded)
			attotime const now = machine().time();
			retro_usec_t usec = m_frame_time.reference;
			if (!m_last_run_time.is_never() && now > m_last_run_time)
				usec = retro_usec_t((now - m_last_run_time).as_double() * 1e6 + 0.5);
			m_last_run_time = now;
			m_frame_time.callback(usec);
		}
		m_api.run();
	}

	// silent frames tell nothing about time
	u64 const produced = m_audio_frames - before;
	if (m_audio_per_frame > 0.0 && produced)
		m_audio_ahead = std::clamp(m_audio_ahead + double(produced) - m_audio_per_frame, -m_audio_per_frame, 4.0 * m_audio_per_frame);
}

u32 libretro_state::screen_update(screen_device &screen, bitmap_rgb32 &bitmap, const rectangle &cliprect)
{
	const bitmap_rgb32 &frame = m_display ? *m_display : m_frame;
	rectangle clip = cliprect;
	clip &= rectangle(0, frame.width() - 1, 0, frame.height() - 1);
	copybitmap(bitmap, frame, 0, 0, 0, 0, clip);
	return 0;
}


//**************************************************************************
//  INPUT
//**************************************************************************

int16_t libretro_state::input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
	if (port >= MAX_PADS)
		return 0;

	switch (device & RETRO_DEVICE_MASK)
	{
	case RETRO_DEVICE_JOYPAD:
	{
		u32 const pad = m_pads[port]->read();
		if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
			return int16_t(pad);
		return (id < 16) ? BIT(pad, id) : 0;
	}

	case RETRO_DEVICE_ANALOG:
		if (index == RETRO_DEVICE_INDEX_ANALOG_LEFT)
		{
			ioport_port &axis = (id == RETRO_DEVICE_ID_ANALOG_X) ? *m_stick_x[port] : *m_stick_y[port];
			return int16_t(std::clamp<int>(int(axis.read()) - 0x8000, -0x7fff, 0x7fff));
		}
		if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON)
			return (id < 16 && BIT(m_pads[port]->read(), id)) ? 0x7fff : 0;
		return 0;

	// light gun aim from MAME's light gun inputs (gun or mouse), from one
	// edge of the screen to the other, its buttons are the player's buttons:
	// trigger on Button 1, reload on Button 2 like MAME gun games
	case RETRO_DEVICE_LIGHTGUN:
	case RETRO_DEVICE_POINTER:
	{
		int const x = std::clamp<int>(int(m_gun_x[port]->read()) - 0x8000, -0x7fff, 0x7fff);
		int const y = std::clamp<int>(int(m_gun_y[port]->read()) - 0x8000, -0x7fff, 0x7fff);
		bool const offscreen = (std::abs(x) >= 0x7fff) || (std::abs(y) >= 0x7fff);
		u32 const pad = m_pads[port]->read();
		if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_POINTER)
		{
			switch (id)
			{
			case RETRO_DEVICE_ID_POINTER_X:            return (index == 0) ? x : 0;
			case RETRO_DEVICE_ID_POINTER_Y:            return (index == 0) ? y : 0;
			case RETRO_DEVICE_ID_POINTER_PRESSED:      return (index == 0) && BIT(pad, RETRO_DEVICE_ID_JOYPAD_Y);
			case RETRO_DEVICE_ID_POINTER_COUNT:        return BIT(pad, RETRO_DEVICE_ID_JOYPAD_Y);
			case RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN: return offscreen;
			default:                                   return 0;
			}
		}
		switch (id)
		{
		case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X:     return x;
		case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y:     return y;
		case RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN: return offscreen;
		case RETRO_DEVICE_ID_LIGHTGUN_TRIGGER:      return BIT(pad, RETRO_DEVICE_ID_JOYPAD_Y);   // Button 1
		case RETRO_DEVICE_ID_LIGHTGUN_RELOAD:       return BIT(pad, RETRO_DEVICE_ID_JOYPAD_B);   // Button 2
		case RETRO_DEVICE_ID_LIGHTGUN_AUX_A:        return BIT(pad, RETRO_DEVICE_ID_JOYPAD_A);   // Button 3
		case RETRO_DEVICE_ID_LIGHTGUN_AUX_B:        return BIT(pad, RETRO_DEVICE_ID_JOYPAD_L);   // Button 4
		case RETRO_DEVICE_ID_LIGHTGUN_AUX_C:        return BIT(pad, RETRO_DEVICE_ID_JOYPAD_X);   // Button 5
		case RETRO_DEVICE_ID_LIGHTGUN_START:        return BIT(pad, RETRO_DEVICE_ID_JOYPAD_START);
		case RETRO_DEVICE_ID_LIGHTGUN_SELECT:       return BIT(pad, RETRO_DEVICE_ID_JOYPAD_SELECT);
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP:      return BIT(pad, RETRO_DEVICE_ID_JOYPAD_UP);
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN:    return BIT(pad, RETRO_DEVICE_ID_JOYPAD_DOWN);
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT:    return BIT(pad, RETRO_DEVICE_ID_JOYPAD_LEFT);
		case RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT:   return BIT(pad, RETRO_DEVICE_ID_JOYPAD_RIGHT);
		default:                                    return 0;   // the old relative X/Y aren't supported
		}
	}

	case RETRO_DEVICE_KEYBOARD:
		if (!has_keyboard())
		{
			want_keyboard();
			return 0;
		}
		return (id < m_key_index.size() && m_key_index[id] >= 0) ? key_pressed(m_key_index[id]) : 0;

	default:
		return 0;
	}
}

// the input menu shows what the core calls each button for the loaded game,
// after the MAME name: "P1 Button 2: C"; buttons it doesn't describe keep
// the MAME name
void libretro_state::name_inputs(const retro_input_descriptor *descriptors)
{
	auto const field_of = [] (ioport_port &port, ioport_value mask) -> ioport_field *
	{
		for (ioport_field &field : port.fields())
			if (field.mask() & mask)
				return &field;
		return nullptr;
	};

	for (unsigned port = 0; port < MAX_PADS; port++)
		for (ioport_port *ioport : { m_pads[port].target(), m_stick_x[port].target(), m_stick_y[port].target() })
			for (ioport_field &field : ioport->fields())
				field.live().name.clear();

	for (auto *desc = descriptors; desc && desc->description; desc++)
	{
		if (desc->port >= MAX_PADS || !*desc->description)
			continue;

		ioport_field *field = nullptr;
		switch (desc->device & RETRO_DEVICE_MASK)
		{
		case RETRO_DEVICE_JOYPAD:
			if (desc->id < 16)
				field = field_of(*m_pads[desc->port], 1U << desc->id);
			break;
		case RETRO_DEVICE_ANALOG:
			if (desc->index == RETRO_DEVICE_INDEX_ANALOG_LEFT)
				field = field_of((desc->id == RETRO_DEVICE_ID_ANALOG_X) ? *m_stick_x[desc->port] : *m_stick_y[desc->port], ~ioport_value(0));
			break;
		}

		// some cores describe a button twice, the first one is kept
		if (field && field->live().name.empty())
			field->live().name = field->name() + ": " + desc->description;
	}
}

// the keyboard is only on libretro_kbd: with it MAME starts with the UI
// controls disabled (Scroll Lock toggles them), which console cores don't want;
// the restart is asked from the first VBLANK, MAME drops it while starting
void libretro_state::want_keyboard()
{
	if (has_keyboard() || !m_next_system.empty())
		return;

	m_next_system = std::string(machine().system().name) + "_kbd";
	if (driver_list::find(m_next_system.c_str()) < 0)
	{
		m_next_system = "-";
		return;
	}
	osd_printf_info("libretro: %s uses the keyboard, restarting as %s\n", m_library_name, m_next_system);
}

// the state of the keys turned into events, before each retro_run
void libretro_state::send_key_events()
{
	if (!m_key_event || !has_keyboard())
		return;

	u32 state[KEY_PORTS];
	for (unsigned i = 0; i < KEY_PORTS; i++)
		state[i] = m_keys[i]->read();
	auto const down = [&state] (unsigned retrok)
	{
		for (unsigned i = 0; i < std::size(RETRO_KEYS); i++)
			if (RETRO_KEYS[i].retrok == retrok)
				return BIT(state[i / 32], i % 32) != 0;
		return false;
	};

	for (unsigned i = 0; i < std::size(RETRO_KEYS); i++)
	{
		bool const now = BIT(state[i / 32], i % 32);
		if (now == bool(BIT(m_key_state[i / 32], i % 32)))
			continue;

		retro_key_info const &key = RETRO_KEYS[i];
		if (now && key.retrok == RETROK_CAPSLOCK)
			m_caps_lock = !m_caps_lock;
		if (now && key.retrok == RETROK_NUMLOCK)
			m_num_lock = !m_num_lock;

		bool const shift = down(RETROK_LSHIFT) || down(RETROK_RSHIFT);
		uint16_t modifiers = 0;
		if (shift) modifiers |= RETROKMOD_SHIFT;
		if (down(RETROK_LCTRL) || down(RETROK_RCTRL)) modifiers |= RETROKMOD_CTRL;
		if (down(RETROK_LALT) || down(RETROK_RALT)) modifiers |= RETROKMOD_ALT;
		if (down(RETROK_LSUPER) || down(RETROK_RSUPER)) modifiers |= RETROKMOD_META;
		if (m_caps_lock) modifiers |= RETROKMOD_CAPSLOCK;
		if (m_num_lock) modifiers |= RETROKMOD_NUMLOCK;

		// the character goes with the key press only, caps lock shifts letters
		char32_t ch = 0;
		if (now && key.ch && key.ch < UCHAR_PRIVATE)
		{
			bool const letter = (key.ch >= 'a') && (key.ch <= 'z');
			ch = ((shift != (letter && m_caps_lock)) && key.shifted) ? key.shifted : key.ch;
		}
		m_key_event(now, key.retrok, ch, modifiers);
	}
	std::copy(std::begin(state), std::end(state), std::begin(m_key_state));
}


//**************************************************************************
//  BATTERY SAVE RAM AND CLOCK
//**************************************************************************

void libretro_state::load_memory(unsigned id, const char *extension)
{
	void *const data = m_api.get_memory_data(id);
	size_t const size = m_api.get_memory_size(id);
	if (!data || !size)
		return;

	emu_file file(machine().options().nvram_directory(), OPEN_FLAG_READ);
	if (!file.open(std::string("libretro" PATH_SEPARATOR) + m_content_name + extension))
		file.read(data, size);
}

void libretro_state::save_memory(unsigned id, const char *extension)
{
	void *const data = m_api.get_memory_data(id);
	size_t const size = m_api.get_memory_size(id);
	if (!data || !size)
		return;

	emu_file file(machine().options().nvram_directory(), OPEN_FLAG_WRITE | OPEN_FLAG_CREATE | OPEN_FLAG_CREATE_PATHS);
	if (!file.open(std::string("libretro" PATH_SEPARATOR) + m_content_name + extension))
		file.write(data, size);
}


//**************************************************************************
//  MACHINE
//**************************************************************************

void libretro_state::machine_start()
{
	emu_options const &options = machine().options();
	m_core_path = options.libretro_core();
	m_system_dir = options.libretro_system_directory();
	m_save_dir = std::string(options.nvram_directory()) + PATH_SEPARATOR "libretro";

	if (m_core_path.empty())
		throw emu_fatalerror("libretro: no core specified, use -L\n");

	m_frame.allocate(640, 480);

	machine().configuration().config_register(
			"libretro_input",
			configuration_manager::load_delegate(&libretro_state::input_config_load, this),
			configuration_manager::save_delegate(&libretro_state::input_config_save, this));

	m_key_index.assign(RETROK_LAST, -1);
	for (unsigned i = 0; i < std::size(RETRO_KEYS); i++)
		m_key_index[RETRO_KEYS[i].retrok] = i;

	load_core();

	s_instance = this;
	m_api.set_environment(env_callback);
	m_api.init();
	m_api.set_video_refresh(video_callback);
	m_api.set_audio_sample(audio_callback);
	m_api.set_audio_sample_batch(audio_batch_callback);
	m_api.set_input_poll(input_poll_callback);
	m_api.set_input_state(input_state_callback);

	load_content();
	m_loaded = true;

	for (unsigned port = 0; port < MAX_PADS; port++)
	{
		m_port_device[port] = RETRO_DEVICE_JOYPAD;
		m_api.set_controller_port_device(port, RETRO_DEVICE_JOYPAD);
	}

	retro_system_av_info av = { };
	m_api.get_system_av_info(&av);
	apply_av_info(av);

	// hardware rendered core: its context, then let it create its resources
	if (m_hw_requested)
	{
		m_gl = std::make_unique<libretro_gl>();
		if (!m_gl->create(m_hw, std::max(av.geometry.max_width, av.geometry.base_width), std::max(av.geometry.max_height, av.geometry.base_height), options.libretro_gl_device(), options.libretro_gl_readback()))
			throw emu_fatalerror("libretro: can't create the OpenGL context for %s: %s\n", m_library_name, m_gl->error());
		osd_printf_info("libretro: hardware rendering on %s\n", m_gl->description());

		libretro_gl_scope scope(m_gl.get());
		if (m_hw.context_reset)
			m_hw.context_reset();
	}

	load_memory(RETRO_MEMORY_SAVE_RAM, ".srm");
	load_memory(RETRO_MEMORY_RTC, ".rtc");
	machine().add_notifier(MACHINE_NOTIFY_EXIT, machine_notify_delegate(&libretro_state::machine_exit, this));

	// MAME save states wrap the core's own serialization
	libretro_gl_scope scope(m_gl.get());
	size_t const state_size = m_api.serialize_size();
	if (state_size)
	{
		m_state.resize(state_size);
		save_item(NAME(m_state));
		machine().save().register_presave(save_prepost_delegate(FUNC(libretro_state::state_presave), this));
		machine().save().register_postload(save_prepost_delegate(FUNC(libretro_state::state_postload), this));
	}
}

void libretro_state::state_presave()
{
	libretro_gl_scope scope(m_gl.get());
	m_api.serialize(m_state.data(), m_state.size());
}

void libretro_state::state_postload()
{
	libretro_gl_scope scope(m_gl.get());
	m_api.unserialize(m_state.data(), m_state.size());
	m_audio_ahead = 0.0;
}

void libretro_state::machine_reset()
{
	// the core starts in its reset state, only forward later resets
	if (std::exchange(m_started, true))
	{
		libretro_gl_scope scope(m_gl.get());
		m_api.reset();
	}
}

void libretro_state::machine_exit()
{
	save_memory(RETRO_MEMORY_SAVE_RAM, ".srm");
	save_memory(RETRO_MEMORY_RTC, ".rtc");
	log_perf_counters();

	m_loaded = false;
	{
		libretro_gl_scope scope(m_gl.get());
		// the context goes before the game, like RetroArch: LRPS2 pauses its
		// CPU thread in context_destroy and waits forever once it's stopped
		if (m_gl && m_hw.context_destroy)
			m_hw.context_destroy();
		m_api.unload_game();
		m_api.deinit();
	}
	m_gl.reset();
	m_perf_counters.clear();  // owned by the core
	s_instance = nullptr;

	if (!m_temp_content.empty())
	{
		std::error_code ec;
		std::filesystem::remove(m_temp_content, ec);
	}

	// the hard reset that follows starts this system, with the same options
	if (!m_next_system.empty() && m_next_system != "-")
		machine().options().set_system_name(std::string(m_next_system));
}


//**************************************************************************
//  INPUT PORTS
//**************************************************************************

// MAME buttons by rows, like a six button cabinet: bottom row Y B A is 1 to 3,
// top row L X R is 4 to 6 (A B C X Y Z on Sega cores)
#define RETROPAD(n) \
	PORT_START(util::string_format("PAD%u", n).c_str()) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_B,      IP_ACTIVE_HIGH, IPT_BUTTON2)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_Y,      IP_ACTIVE_HIGH, IPT_BUTTON1)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_SELECT, IP_ACTIVE_HIGH, IPT_SELECT)                            PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_START,  IP_ACTIVE_HIGH, IPT_START)                             PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_UP,     IP_ACTIVE_HIGH, IPT_JOYSTICK_UP)    PORT_8WAY          PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_DOWN,   IP_ACTIVE_HIGH, IPT_JOYSTICK_DOWN)  PORT_8WAY          PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_LEFT,   IP_ACTIVE_HIGH, IPT_JOYSTICK_LEFT)  PORT_8WAY          PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_RIGHT,  IP_ACTIVE_HIGH, IPT_JOYSTICK_RIGHT) PORT_8WAY          PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_A,      IP_ACTIVE_HIGH, IPT_BUTTON3)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_X,      IP_ACTIVE_HIGH, IPT_BUTTON5)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_L,      IP_ACTIVE_HIGH, IPT_BUTTON4)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_R,      IP_ACTIVE_HIGH, IPT_BUTTON6)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_L2,     IP_ACTIVE_HIGH, IPT_BUTTON7)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_R2,     IP_ACTIVE_HIGH, IPT_BUTTON8)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_L3,     IP_ACTIVE_HIGH, IPT_BUTTON9)                           PORT_PLAYER(n) \
	PORT_BIT(1U << RETRO_DEVICE_ID_JOYPAD_R3,     IP_ACTIVE_HIGH, IPT_BUTTON10)                          PORT_PLAYER(n) \
	PORT_START(util::string_format("STICKX%u", n).c_str()) \
	PORT_BIT(0xffff, 0x8000, IPT_AD_STICK_X) PORT_MINMAX(0, 0xffff) PORT_SENSITIVITY(100) PORT_KEYDELTA(0x800) PORT_PLAYER(n) \
	PORT_START(util::string_format("STICKY%u", n).c_str()) \
	PORT_BIT(0xffff, 0x8000, IPT_AD_STICK_Y) PORT_MINMAX(0, 0xffff) PORT_SENSITIVITY(100) PORT_KEYDELTA(0x800) PORT_PLAYER(n) \
	PORT_START(util::string_format("GUNX%u", n).c_str()) \
	PORT_BIT(0xffff, 0x8000, IPT_LIGHTGUN_X) PORT_MINMAX(0, 0xffff) PORT_SENSITIVITY(100) PORT_KEYDELTA(0x800) PORT_PLAYER(n) \
	PORT_START(util::string_format("GUNY%u", n).c_str()) \
	PORT_BIT(0xffff, 0x8000, IPT_LIGHTGUN_Y) PORT_MINMAX(0, 0xffff) PORT_SENSITIVITY(100) PORT_KEYDELTA(0x800) PORT_PLAYER(n)

INPUT_PORTS_START( libretro )
	for (unsigned n = 1; n <= MAX_PADS; n++)
	{
		RETROPAD(n)
	}
INPUT_PORTS_END

INPUT_PORTS_START( libretro_kbd )
	PORT_INCLUDE( libretro )
	for (unsigned i = 0; i < std::size(RETRO_KEYS); i++)
	{
		retro_key_info const &key = RETRO_KEYS[i];
		if (!(i % 32))
			PORT_START(util::string_format("KEY%u", i / 32).c_str())
		PORT_BIT(1U << (i % 32), IP_ACTIVE_HIGH, IPT_KEYBOARD) PORT_NAME(key.name) PORT_CODE(key.code)
		// one PORT_CHAR per shift state
		if (key.ch)
			PORT_CHAR(key.ch)
		if (key.shifted)
			PORT_CHAR(key.shifted)
	}
INPUT_PORTS_END


//**************************************************************************
//  MACHINE CONFIGURATION
//**************************************************************************

void libretro_state::libretro(machine_config &config)
{
	// reconfigured at start with the geometry and timing of the core
	SCREEN(config, m_screen, SCREEN_TYPE_RASTER);
	m_screen->set_refresh_hz(60);
	m_screen->set_size(320, 240);
	m_screen->set_visarea(0, 319, 0, 239);
	m_screen->set_video_attributes(VIDEO_UPDATE_AFTER_VBLANK);
	m_screen->set_screen_update(FUNC(libretro_state::screen_update));
	m_screen->screen_vblank().set(FUNC(libretro_state::vblank));

	SPEAKER(config, "speaker", 2).front();
	LIBRETRO_CART(config, m_cart, 0);

	LIBRETRO_SOUND(config, m_sound, 0);
	m_sound->add_route(0, "speaker", 1.0, 0);
	m_sound->add_route(1, "speaker", 1.0, 1);
}


ROM_START( libretro )
ROM_END

ROM_START( libretro_kbd )
ROM_END

} // anonymous namespace


//    YEAR  NAME      PARENT  COMPAT  MACHINE   INPUT     CLASS           INIT        COMPANY     FULLNAME            FLAGS
CONS( 2026, libretro, 0,      0,      libretro, libretro, libretro_state, empty_init, "libretro core", "libretro core", MACHINE_SUPPORTS_SAVE )
CONS( 2026, libretro_kbd, libretro, 0, libretro, libretro_kbd, libretro_state, empty_init, "libretro core", "libretro core (keyboard)", MACHINE_SUPPORTS_SAVE )
