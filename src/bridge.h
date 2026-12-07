// External-tool bridge: lets an outside program read and write the game's
// memory, press buttons, step frames, take screenshots and save or load
// states over TCP, for modding and automated testing.
//
// It speaks the protocol of BizHawk's Lua bridge for mcp-bizhawk
// (https://github.com/dmang-dev/mcp-bizhawk), so that MCP server, and through
// it Claude Code, can drive the game unchanged. The program connects out, as
// BizHawk does: start it with --socket_ip=127.0.0.1 --socket_port=8766 and
// the server listening there. Once per frame it sends "READY" (or "RESULT
// <json>" with the answer to the last command) and the server replies "NONE"
// or a command {"id","method","params"}. Lines may carry BizHawk's
// "<length> " prefix; both sides accept it either way.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool (*is_paused)(void);
    void (*set_paused)(bool on);
    void (*reset)(void);                    // power-cycle, as Menu > Reset game
    bool (*load_state)(const char *path);   // with the frontend's own bookkeeping
    bool (*netplay)(void);                  // in a netplay session: nothing may change the machine
} bridge_hooks_t;

extern const char *opt_socket_ip;           // --socket_ip (main.c)
extern int opt_socket_port;                 // --socket_port

void bridge_start(const char *ip, int port, const bridge_hooks_t *hooks);
void bridge_stop(void);
bool bridge_enabled(void);
// Once per pass of the frontend's loop, paused or not: network I/O and
// commands that need no frames.
void bridge_poll(void);
// A command is waiting for frames to run (frame_advance, play_input_sequence):
// the frontend runs them even while paused.
bool bridge_busy(void);
// Around each emulated frame: add the bridge's buttons (BTN_* bits per
// player), then let it count the frame, observe and stop.
void bridge_frame_inputs(uint32_t held[2]);
void bridge_frame_done(void);
