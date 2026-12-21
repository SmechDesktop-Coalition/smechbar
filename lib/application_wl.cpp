// SPDX-FileCopyrightText: 2026 Smech <andreiionutstefan.smech@gmail.com>, <smech@smech.xyz>
// SPDX-FileCopyrightText: jmanc3 and the other contributors of Winbar (parts taken from Winbar's own files)
// SPDX-License-Identifier: GPL-3.0-only
// The Wayland engine of Winbar (target winbar-wl).  It replaces lib/application.cpp, the X11 engine, and implements the
// same App / AppClient interface and the platform seam (lib/platform.h) on Wayland:
//   * every window of Winbar (the start menu, its popups, its drag icon) is a wlr-layer-shell surface on the overlay
//     layer, placed at absolute screen coordinates (anchored top-left, exclusive zone -1, margins = position);
//   * pixels: cairo draws into an image surface; every painted frame is copied into a fresh wl_shm buffer;
//   * input: wl_pointer and wl_keyboard (keymap from the compositor, key repeat in the client);
//   * popups: a transparent full-screen "catcher" surface below them closes them when the user clicks elsewhere.
// The parts that do not touch the display server (timers, animations, painting of containers, hit testing, mouse and key
// dispatch to containers) are copied from application.cpp unchanged, so both engines behave the same.
// Not here: the OpenGL path (no client uses it), window thumbnails, drag and drop (platform_* below are reported as
// unsupported and the menus already handle that).  See WAYLAND-PORT.md.

#include "application.h"

#include "utility.h"
#include "dpi.h"
#include "defer.h"
#include "../src/config.h"
#include "../src/main.h"
#include "../src/settings_menu.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <poll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-client.h"
#include "wlr-layer-shell-unstable-v1-client.h"
#include "blur-client.h"

// ======================================================================================================================
// Generic code, copied from application.cpp (timers, polling, animations, painting, hit testing, dispatch)
// ======================================================================================================================

// ---- application.cpp lines 83-115 ----
void timeout_stop_and_remove_timeout(App *app, Timeout *timeout) {
    for (int timeout_index = 0; timeout_index < app->timeouts.size(); timeout_index++) {
        Timeout *t = app->timeouts[timeout_index];
        if (t->file_descriptor == timeout->file_descriptor) {
            if (t->client) {
                // printf("Timeout Removed: client = %s, fd = %d\n", t->client->name.data(), t->file_descriptor);
            } else {
                // printf("Timeout Removed: noclient, fd = %d\n", t->file_descriptor);
            }
            app->timeouts.erase(app->timeouts.begin() + timeout_index);
            // remove from polled_descriptors
            for (int i = 0; i < app->descriptors_being_polled.size(); i++) {
                if (app->descriptors_being_polled[i].file_descriptor == timeout->file_descriptor) {
                    app->descriptors_being_polled.erase(app->descriptors_being_polled.begin() + i);
                    break;
                }
            }
            close(timeout->file_descriptor);
            delete timeout;
            return;
        }
    }
}

void timeout_add(App *app, Timeout *t) {
    if (t->client) {
        // printf("Timeout added: client = %s, fd = %d\n", t->client->name.data(), t->file_descriptor);
    } else {
        // printf("Timeout added: noclient, fd = %d\n", t->file_descriptor);
    }
    
    app->timeouts.push_back(t);
}

// ---- application.cpp lines 304-315 ----
bool poll_descriptor(App *app, int file_descriptor, int events, void (*function)(App *, int, void *), void *user_data,
                     std::string text) {
#ifdef TRACY_ENABLE
    ZoneScoped;
#endif
    if (!app || !app->running) return false;
    
    PolledDescriptor polled = {file_descriptor, text, function, user_data};
    app->descriptors_being_polled.push_back(polled);
    
    return true;
}

// ---- application.cpp lines 355-403 ----
void timeout_poll_wakeup(App *app, int fd, void *) {
    std::lock_guard lock(app->thread_mutex);
    
    bool keep_running = false;
    for (int timeout_index = 0; timeout_index < app->timeouts.size(); timeout_index++) {
        Timeout *timeout = app->timeouts[timeout_index];
        if (timeout->file_descriptor == fd) {
            if (timeout->kill) {
                keep_running = false;
                timeout_stop_and_remove_timeout(app, timeout);
                break;
            }

			std::weak_ptr<bool> alive = timeout->lifetime;
            if (timeout->function)
                timeout->function(app, timeout->client, timeout, timeout->user_data);
            if (!alive.lock())
                return;
            if ((keep_running = timeout->keep_running))
                break;
            
            timeout_stop_and_remove_timeout(app, timeout);
            break;
        }
    }
    
    int BUFFER_SIZE = 400;
    char buffer[BUFFER_SIZE];
    read(fd, buffer, BUFFER_SIZE);
    
    if (keep_running)
        return;
    
    for (int i = 0; i < app->descriptors_being_polled.size(); i++) {
        if (app->descriptors_being_polled[i].file_descriptor == fd) {
            app->descriptors_being_polled.erase(app->descriptors_being_polled.begin() + i);
            return;
        }
    }
}

App::App() {
}

App::~App() {
    for (auto c : cleaners) {
        c();
    }
}

// ---- application.cpp lines 409-415 ----
std::vector<Container *>
pierced_containers(App *app, AppClient *client, int x, int y);

std::vector<Container *>
concerned_containers(App *app, AppClient *client);

void set_active(AppClient *client, const std::vector<Container *> &active_containers, Container *c, bool state);

// ---- application.cpp lines 417-485 ----
static void deliver_fine_scroll_event(App *app, int horizontal, int vertical, bool came_from_touchpad) {
    if (came_from_touchpad)
        app->last_touchpad_time = app->current;
   
    for (auto *client: app->clients) {
        if (client->root) {
//            if (client->root->children.empty())
//                continue;
        } else {
            continue;
        }
        
        if (client->inside) {
            double x = client->mouse_current_x;
            double y = client->mouse_initial_y;
            
            client->mouse_initial_x = x;
            client->mouse_initial_y = y;
            client->mouse_current_x = x;
            client->mouse_current_y = y;
            std::vector<Container *> pierced = pierced_containers(app, client, x, y);
            std::vector<Container *> concerned = concerned_containers(app, client);
            
            // pierced   are ALL the containers under the mouse
            // concerned are all the containers which have concerned state on
            // handle_mouse_button can be the catalyst for sending out when_mouse_down and
            // when_scrolled
            
            std::vector<Container *> mouse_downed;
            
            for (int i = 0; i < pierced.size(); i++) {
                auto p = pierced[i];
                
                // pierced[0] will always be the top or "real" container we are actually
                // clicking on therefore everyone else in the list needs to set
                // receive_events_even_if_obstructed to true to receive events
                if (i != 0 && (!p->receive_events_even_if_obstructed_by_one &&
                               !p->receive_events_even_if_obstructed)) {
                    continue;
                }
                if (i != 0) {
                    if (p->receive_events_even_if_obstructed) {
                    
                    } else if (p->receive_events_even_if_obstructed_by_one && p != pierced[0]->parent) {
                        continue;
                    }
                }
                
                p->state.concerned = true;// Make sure this container is concerned
                
                if (p->when_fine_scrolled) {
                    p->when_fine_scrolled(client, client->cr, p, -horizontal, -vertical, came_from_touchpad);
                }
                
                handle_mouse_motion(app, client, x, y);
            }
            // TODO: why did we reset the active state on scrolls? I don't think it makes sense
//            if (client->child_popup == nullptr) {
//                set_active(client, mouse_downed, client->root, false);
//            } else {
//                if (!bounds_contains(*client->child_popup->bounds, pointer_reply->root_x, pointer_reply->root_y)) {
//                    set_active(client, mouse_downed, client->root, false);
//                }
//            }
            
            request_refresh(app, client);
        }
    }
}

// ---- application.cpp lines 1383-1398 ----
void init_client(AppClient *client) {
#ifdef TRACY_ENABLE
    ZoneScoped;
#endif
    client->window = 0;
    client->bounds = new Bounds();
    client->root = new Container();
    // These are -100 because we need a number that isn't in the windows bounds 0..width 0..height.
    client->mouse_initial_x = -100;
    client->mouse_initial_y = -100;
    client->mouse_current_x = -100;
    client->mouse_current_y = -100;
    client->window_supports_transparency = false;
    client->cr = nullptr;
    client->colormap = 0;
}

// ---- application.cpp lines 1413-1440 ----
AppClient *
client_by_name(App *app, const std::string &target_name) {
    for (AppClient *possible_client: app->clients)
        if (target_name == possible_client->name)
            return possible_client;
    
    return nullptr;
}

AppClient *
client_by_window(App *app, xcb_window_t target_window) {
    for (AppClient *possible_client: app->clients)
        if (target_window == possible_client->window)
            return possible_client;
    
    return nullptr;
}

bool valid_client(App *app, AppClient *target_client) {
    if (target_client == nullptr)
        return false;
    
    for (AppClient *client: app->clients)
        if (target_client == client)
            return true;
    
    return false;
}

// ---- application.cpp lines 1511-1552 ----
void paint_client_timeout(App *app, AppClient *client, Timeout *, void *) {
    client->refresh_already_queued = false;
    client_paint(app, client);
}

void request_refresh(App *app, AppClient *client, bool forced) {
#ifdef TRACY_ENABLE
    ZoneScoped;
#endif
    if (app != nullptr && client != nullptr && forced) {
        client_paint(app, client);
    }
    if (app == nullptr || client == nullptr || client->refresh_already_queued)
        return;
    float fps = client->fps;
    if (fps != 0)
        fps = 1000 / fps;
    client->refresh_already_queued = true;
    app_timeout_create(app, client, client->limit_fps ? fps : 0, paint_client_timeout, nullptr, "request_refresh(app, client)");
}

void client_animation_paint(App *app, AppClient *client, Timeout *, void *user_data);

void client_register_animation(App *app, AppClient *client) {
    if (app == nullptr || !app->running)
        return;
    if (client->animations_running == 0) {
        float fps = client->fps;
        if (fps != 0)
            fps = 1000 / fps;
        app_timeout_create(app, client, fps, client_animation_paint, nullptr, const_cast<char *>(__PRETTY_FUNCTION__));
    }
    client->animations_running++;
}

void client_unregister_animation(App *app, AppClient *client) {
    if (app == nullptr || !app->running)
        return;
    client->animations_running--;
    // TODO: why can this even occur in the first place
    assert(client->animations_running >= 0);
}

// ---- application.cpp lines 1674-1678 ----
void client_close_threaded(App *app, AppClient *client) {
    if (client) {
        client->marked_to_close = true;
    }
}

// ---- application.cpp lines 1680-1777 ----
void client_replace_root(App *app, AppClient *client, Container *new_root) {
    if (valid_client(app, client)) {
        delete client->root;
        client->root = new_root;
    }
}

void client_layout(App *app, AppClient *client) {
    if (valid_client(app, client)) {
        Bounds copy = *client->bounds;
        copy.x = 0;
        copy.y = 0;
        layout(client, client->cr, client->root, copy);
    }
}

void paint_container(App *app, AppClient *client, Container *container) {
    if (container == nullptr || !container->exists) {
        return;
    }
    
    if (valid_client(app, client)) {
        if (container->when_paint && client->cr) {
            container->when_paint(client, client->cr, container);
        }
    
        if (!container->automatically_paint_children) {
            return;
        }
    
        if (container->type == ::newscroll) {
            auto s = (ScrollContainer *) container;
            std::vector<int> render_order;
            for (int i = 0; i < s->content->children.size(); i++) {
                render_order.push_back(i);
            }
            std::sort(render_order.begin(), render_order.end(), [s](int a, int b) -> bool {
                return s->content->children[a]->z_index < s->content->children[b]->z_index;
            });
            
            for (auto index: render_order) {
                cairo_save(client->cr);
                set_rect(client->cr, container->real_bounds);
                cairo_clip(client->cr);
                
                if (overlaps(s->content->children[index]->real_bounds, s->real_bounds)) {
                    paint_container(app, client, s->content->children[index]);
                }
                cairo_restore(client->cr);
            }
            
            if (s->right && s->right->exists)
                paint_container(app, client, s->right);
            if (s->bottom && s->bottom->exists)
                paint_container(app, client, s->bottom);
        } else {
            // What we already do
            // TODO: check if any childrens z_index is non zero first as an optimization
            // so we don't have to sort if we don't need it Only sort render_order
            // indexes by z_index rather than the actual children list themselves
            std::vector<int> render_order;
            for (int i = 0; i < container->children.size(); i++) {
                render_order.push_back(i);
            }
            std::sort(render_order.begin(), render_order.end(), [container](int a, int b) -> bool {
                return container->children[a]->z_index < container->children[b]->z_index;
            });
        
            if (container->clip_children) {
                for (auto index: render_order) {
                    if (overlaps(container->children[index]->real_bounds, container->real_bounds)) {
                        if (container->clip) {
                            cairo_save(client->cr);
                            set_rect(client->cr, container->real_bounds);
                            cairo_clip(client->cr);
                        }
                        paint_container(app, client, container->children[index]);
                        if (container->clip) {
                            cairo_restore(client->cr);
                        }
                    }
                }
            } else {
                for (auto index: render_order) {
                    if (container->clip) {
                        cairo_save(client->cr);
                        set_rect(client->cr, container->real_bounds);
                        cairo_clip(client->cr);
                    }
                    paint_container(app, client, container->children[index]);
                    if (container->clip) {
                        cairo_restore(client->cr);
                    }
                }
            }
        }
    }
}

// ---- application.cpp lines 1869-2081 ----
void fill_list_with_concerned(std::vector<Container *> &containers, Container *parent) {
    if (parent->type == ::newscroll) {
        auto s = (ScrollContainer *) parent;
        for (auto child: s->content->children)
            fill_list_with_concerned(containers, child);
        if (s->right)
            fill_list_with_concerned(containers, s->right);
        if (s->bottom)
            fill_list_with_concerned(containers, s->bottom);
    } else {
        for (auto child: parent->children)
            fill_list_with_concerned(containers, child);
    }
    
    if (parent->state.concerned && parent->exists) {
        containers.push_back(parent);
    }
}

std::vector<Container *>
concerned_containers(App *app, AppClient *client) {
    std::vector<Container *> containers;
    
    fill_list_with_concerned(containers, client->root);
    
    return containers;
}

void fill_list_with_pierced(std::vector<Container *> &containers, Container *parent, int x, int y) {
    if (!parent->exists)
        return;
    if (parent->type == ::newscroll) {
        auto s = (ScrollContainer *) parent;
        for (auto child: s->content->children) {
            if (child->interactable) {
                // parent->real_bounds w and h need to be subtracted by right and bottom if they exist
                auto real_bounds_copy = parent->real_bounds;
                if (s->right && s->right->exists)
                    real_bounds_copy.w -= s->right->real_bounds.w;
                if (s->bottom && s->bottom->exists)
                    real_bounds_copy.h -= s->bottom->real_bounds.h;
                if (!bounds_contains(real_bounds_copy, x, y))
                    continue;
                fill_list_with_pierced(containers, child, x, y);
            }
        }
        if (s->right && s->right->exists)
            fill_list_with_pierced(containers, s->right, x, y);
        if (s->bottom && s->bottom->exists)
            fill_list_with_pierced(containers, s->bottom, x, y);
    } else {
        for (auto child: parent->children) {
            if (child->interactable) {
                // check if parent is scrollpane and if so, check if the child is in bounds before calling
                if (parent->type >= ::scrollpane && parent->type <= ::scrollpane_b_never)
                    if (!bounds_contains(parent->real_bounds, x, y))
                        continue;
                fill_list_with_pierced(containers, child, x, y);
            }
        }
    }
    
    if (parent->exists) {
        if (parent->handles_pierced) {
            if (parent->handles_pierced(parent, x, y))
                containers.push_back(parent);
        } else if (bounds_contains(parent->real_bounds, x, y)) {
            containers.push_back(parent);
        }
    }
}

// Should return the list of containers directly underneath the x and y with
// deepest children first in the list
std::vector<Container *>
pierced_containers(App *app, AppClient *client, int x, int y) {
    std::vector<Container *> containers;
    
    fill_list_with_pierced(containers, client->root, x, y);
    
    return containers;
}

bool is_pierced(Container *c, std::vector<Container *> &pierced) {
    for (auto container: pierced) {
        if (container == c) {
            return true;
        }
    }
    return false;
}

void handle_mouse_motion(App *app, AppClient *client, int x, int y) {
#ifdef TRACY_ENABLE
    ZoneScoped;
#endif
    if (!valid_client(app, client)) {
        return;
    }
    // Disabled because of scrolls
    if (false && client->previous_x == x && client->previous_y == y)
        return;
    client->previous_x = client->mouse_current_x;
    client->previous_y = client->mouse_current_y;
    client->mouse_current_x = x;
    client->mouse_current_y = y;
    std::vector<Container *> pierced = pierced_containers(app, client, x, y);
    std::vector<Container *> concerned = concerned_containers(app, client);
    
    // pierced   are ALL the containers under the mouse
    // concerned are all the containers which have concerned state on
    // mouse_motion can be the catalyst for sending out
    // when_mouse_enters_container, when_mouse_motion,
    // when_mouse_leaves_container, when_drag_start, and when_drag
    
    // If container in concerned but not in pierced means
    // when_mouse_leaves_container needs to be called and mouse_hovering needs to
    // be set to false and if the container is not doing anything else like being
    // dragged or pressed then concerned can be set to false
    for (int i = 0; i < concerned.size(); i++) {
        auto c = concerned[i];
        
        bool in_pierced = false;
        for (int j = 0; j < pierced.size(); j++) {
            auto p = pierced[j];
            if (p == c) {
                in_pierced = true;
                break;
            }
        }
        
        if (c->state.mouse_pressing || c->state.mouse_dragging) {
            if (c->state.mouse_dragging) {
                auto move_distance_x = abs(client->mouse_initial_x - client->mouse_current_x);
                auto move_distance_y = abs(client->mouse_initial_y - client->mouse_current_y);
                if (move_distance_x >= c->minimum_x_distance_to_move_before_drag_begins ||
                        move_distance_y >= c->minimum_y_distance_to_move_before_drag_begins) {
                    // handle when_drag
                    if (c->when_drag) {
                        c->when_drag(client, client->cr, c);
                    }
                }
            } else if (c->state.mouse_pressing) {
                auto move_distance_x = abs(client->mouse_initial_x - client->mouse_current_x);
                auto move_distance_y = abs(client->mouse_initial_y - client->mouse_current_y);
                if (move_distance_x >= c->minimum_x_distance_to_move_before_drag_begins ||
                    move_distance_y >= c->minimum_y_distance_to_move_before_drag_begins) {
                    c->state.mouse_dragging = true;
                    if (c->when_drag_start) {
                        c->when_drag_start(client, client->cr, c);
                    }
                }
            }
        } else if (in_pierced) {
            // handle when_mouse_motion
            if (c->when_mouse_motion) {
                c->when_mouse_motion(client, client->cr, c);
            }
        } else {
            // handle when_mouse_leaves_container
            c->state.mouse_hovering = false;
            if (c->when_mouse_leaves_container) {
                c->when_mouse_leaves_container(client, client->cr, c);
            }
            c->state.reset();
        }
    }
    
    bool a_concerned_container_mouse_pressed = false;
    for (int i = 0; i < concerned.size(); i++) {
        auto c = concerned[i];
        
        if (c->state.mouse_pressing || c->state.mouse_dragging)
            a_concerned_container_mouse_pressed = true;
    }
    
    for (int i = 0; i < pierced.size(); i++) {
        auto p = pierced[i];
        
        if (a_concerned_container_mouse_pressed && !p->state.concerned)
            continue;
        
        if (i != 0 && (!p->receive_events_even_if_obstructed_by_one &&
                       !p->receive_events_even_if_obstructed)) {
            continue;
        }
        if (i != 0) {
            if (p->receive_events_even_if_obstructed) {
            
            } else if (p->receive_events_even_if_obstructed_by_one && p != pierced[0]->parent) {
                continue;
            }
        }
        
        if (p->state.concerned)
            continue;
        
        // handle when_mouse_enters_container
        p->state.concerned = true;
        p->state.mouse_hovering = true;
        if (p->when_mouse_enters_container) {
            p->when_mouse_enters_container(client, client->cr, p);
        }
    }
}

void mouse_motion_timeout(App *app, AppClient *client, Timeout *timeout, void *user_data) {
    if (valid_client(app, client)) {
        client->motion_event_timeout = nullptr;
        handle_mouse_motion(app, client, client->motion_event_x, client->motion_event_y);
        request_refresh(app, client);
    }
}

// ---- application.cpp lines 2112-2167 ----
void set_active(AppClient *client, const std::vector<Container *> &active_containers, Container *c, bool state) {
    if (c->type == ::newscroll) {
        auto s = (ScrollContainer *) c;
        for (auto child: s->content->children) {
            set_active(client, active_containers, child, state);
        }
        
        bool will_be_activated = false;
        for (auto active_container: active_containers) {
            if (active_container == s->content) {
                will_be_activated = true;
            }
        }
        if (will_be_activated) {
            if (!s->content->active) {
                s->content->active = true;
                if (s->content->when_active_status_changed) {
                    s->content->when_active_status_changed(client, client->cr, s->content);
                }
            }
        } else {
            if (s->content->active) {
                s->content->active = false;
                if (s->content->when_active_status_changed) {
                    s->content->when_active_status_changed(client, client->cr, s->content);
                }
            }
        }
    } else {
        for (auto child: c->children) {
            set_active(client, active_containers, child, state);
        }
        
        bool will_be_activated = false;
        for (auto active_container: active_containers) {
            if (active_container == c) {
                will_be_activated = true;
            }
        }
        if (will_be_activated) {
            if (!c->active) {
                c->active = true;
                if (c->when_active_status_changed) {
                    c->when_active_status_changed(client, client->cr, c);
                }
            }
        } else {
            if (c->active) {
                c->active = false;
                if (c->when_active_status_changed) {
                    c->when_active_status_changed(client, client->cr, c);
                }
            }
        }
    }
}

// ---- application.cpp lines 2423-2446 ----
static bool is_control(char *buf) {
    return (buf[0] >= 0 && buf[0] < 0x20) || buf[0] == 0x7f;
}

void
send_key_actual(App *app, AppClient *client, Container *container, bool is_string, xkb_keysym_t keysym, char string[64],
                uint16_t mods, xkb_key_direction direction) {
    if (container->type == ::newscroll) {
        auto *s = (ScrollContainer *) container;
        for (auto c: s->content->children) {
            send_key_actual(app, client, c, is_string, keysym, string, mods, direction);
        }
        if (s->content->when_key_event) {
            s->content->when_key_event(client, client->cr, s->content, is_string, keysym, string, mods, direction);
        }
    } else {
        for (auto c: container->children) {
            send_key_actual(app, client, c, is_string, keysym, string, mods, direction);
        }
        if (container->when_key_event) {
            container->when_key_event(client, client->cr, container, is_string, keysym, string, mods, direction);
        }
    }
}

// ---- application.cpp lines 3044-3214 ----
void
client_create_animation(App *app, AppClient *client, double *value, std::shared_ptr<bool> lifetime, double delay,
                        double length, easingFunction easing,
                        double target, void (*finished)(AppClient *), bool relayout) {
    for (auto &animation: client->animations) {
        if (animation.value == value) {
            animation.lifetime = lifetime;
            animation.delay = delay;
            animation.length = length;
            animation.easing = easing;
            animation.target = target;
            animation.start_time = get_current_time_in_ms();
            animation.start_value = *value;
            animation.finished = finished;
            animation.relayout = relayout;
            return;
        }
    }
    
    ClientAnimation animation;
    animation.delay = delay;
    animation.value = value;
    animation.lifetime = lifetime;
    animation.length = length;
    animation.easing = easing;
    animation.target = target;
    animation.start_time = get_current_time_in_ms();
    animation.start_value = *value;
    animation.finished = finished;
    animation.relayout = relayout;
    client->animations.push_back(animation);
    
    client_register_animation(app, client);
}

void
client_create_animation(App *app, AppClient *client, double *value, std::shared_ptr<bool> lifetime, double delay,
                        double length, easingFunction easing,
                        double target) {
    client_create_animation(app, client, value, std::move(lifetime), delay, length, easing, target, nullptr, false);
}

void client_create_animation(App *app,
                             AppClient *client,
                             double *value,
                             std::shared_ptr<bool> lifetime,
                             double delay,
                             double length,
                             easingFunction easing,
                             double target,
                             void (*finished)(AppClient *client)) {
    client_create_animation(app, client, value, std::move(lifetime), delay, length, easing, target, finished, false);
}

void
client_create_animation(App *app, AppClient *client, double *value, std::shared_ptr<bool> lifetime, double delay,
                        double length, easingFunction easing,
                        double target, bool relayout) {
    client_create_animation(app, client, value, std::move(lifetime), delay, length, easing, target, nullptr, relayout);
}

bool app_timeout_stop(App *app,
                      AppClient *client,
                      Timeout *timeout) {
    if (timeout == nullptr)
        return false;
    if (app == nullptr || !app->running) return false;
    for (auto t: app->timeouts) {
        if (t == timeout) {
            timeout->kill = true;
            return true;
        }
    }
    return false;
}

Timeout *app_timeout_replace(App *app,
                             AppClient *client,
                             Timeout *timeout, float timeout_ms,
                             void (*timeout_function)(App *, AppClient *, Timeout *, void *),
                             void *user_data) {
    if (timeout == nullptr) {
        return nullptr;
    }
    if (app == nullptr || !app->running || !timeout_function) return nullptr;
    struct itimerspec time = {0};
    // The division done below converts the timeout_ms into seconds and nanoseconds
    time.it_interval.tv_sec = timeout_ms / 1000;
    time.it_interval.tv_nsec = std::fmod(timeout_ms, 1000) * 1000000;
    time.it_value.tv_sec = timeout_ms / 1000;
    time.it_value.tv_nsec = std::fmod(timeout_ms, 1000) * 1000000;
    
    // If the caller of this function passed in a zero,
    // they probably expected the function to execute as soon as possible,
    // but based on documentation, the timer will never go off if it_value.tv_sec and it_value.tv_nsec
    // are both set to zero.
    // To have the function behave more like what the caller probably expected,
    // we do what we do below and give the timer the smallest possible increment.
    if (timeout_ms == 0) {
        time.it_value.tv_nsec = 1;
    }
    
    if (timerfd_settime(timeout->file_descriptor, 0, &time, nullptr) != 0) {
        return nullptr;
    }
    
    timeout->function = timeout_function;
    timeout->client = client;
    timeout->user_data = user_data;
    timeout->keep_running = false;
    timeout->kill = false;
    
    return timeout;
}

Timeout *
app_timeout_create(App *app, AppClient *client, float timeout_ms,
                   void (*timeout_function)(App *, AppClient *, Timeout *, void *), void *user_data,
                   std::string text) {
    if (app == nullptr || !app->running || !timeout_function) return nullptr;
    int timeout_file_descriptor = timerfd_create(CLOCK_REALTIME, 0);
    if (timeout_file_descriptor == -1) { // error with timerfd_create
        return nullptr;
    }
    
    bool success = poll_descriptor(app, timeout_file_descriptor, EPOLLIN, timeout_poll_wakeup, nullptr, "Timeout");
    if (!success) { // error with poll_descriptor
        for (int i = 0; i < app->descriptors_being_polled.size(); i++) {
            if (app->descriptors_being_polled[i].file_descriptor == timeout_file_descriptor) {
                app->descriptors_being_polled.erase(app->descriptors_being_polled.begin() + i);
                break;
            }
        }
        close(timeout_file_descriptor);
        return nullptr;
    }
    auto timeout = new Timeout;
    timeout->function = timeout_function;
    timeout->client = client;
    timeout->file_descriptor = timeout_file_descriptor;
    timeout->user_data = user_data;
    timeout->keep_running = false;
    timeout->text = text;
    timeout->kill = false;
    timeout_add(app, timeout);
    
    struct itimerspec time = {0};
    // The division done below converts the timeout_ms into seconds and nanoseconds
    time.it_interval.tv_sec = timeout_ms / 1000;
    time.it_interval.tv_nsec = std::fmod(timeout_ms, 1000) * 1000000;
    time.it_value.tv_sec = timeout_ms / 1000;
    time.it_value.tv_nsec = std::fmod(timeout_ms, 1000) * 1000000;
    
    // If the caller of this function passed in a zero,
    // they probably expected the function to execute as soon as possible,
    // but based on documentation, the timer will never go off if it_value.tv_sec and it_value.tv_nsec
    // are both set to zero.
    // To have the function behave more like what the caller probably expected,
    // we do what we do below and give the timer the smallest possible increment.
    if (timeout_ms == 0) {
        time.it_value.tv_nsec = 1;
    }
    
    int settime_success = timerfd_settime(timeout_file_descriptor, 0, &time, nullptr);
    if (settime_success != 0) { // error with timerfd_settime
        delete timeout;
        return nullptr;
    }
    
    return timeout;
}

// ---- application.cpp lines 3273-3472 ----
void client_animation_paint(App *app, AppClient *client, Timeout *timeout, void *user_data) {
    //printf("Client: %s has %d animations running\n", client->name.c_str(), (int) client->animations.size());
#ifdef TRACY_ENABLE
    FrameMarkStart("Animation Paint");
#endif
    bool has = false;
    for (auto c: app->clients)
        if (c == client)
            has = true;
    if (!has) {
         // timeout->keep_running = false; Not needed since if client doesn't exist, timeout has been deleted too (but then how did we get here. No clue.
		return;
    }
    if (!app || !app->running) return;
    
    {
#ifdef TRACY_ENABLE
        ZoneScopedN("update animating values");
#endif
        long now = get_current_time_in_ms();
        
        bool wants_to_relayout = false;
        
        auto finish_animation = [&](ClientAnimation &animation) {
            *animation.value = animation.target;
            animation.done = true;
            if (animation.relayout)
                wants_to_relayout = true;
            client_unregister_animation(app, client);
            if (animation.finished) {
                animation.finished(client);
            }
        };
        
        for (auto &animation: client->animations) {
            if (!animation.lifetime.lock()) {
                animation.done = true;
                client_unregister_animation(app, client);
                continue;
            }
            if (!std::isfinite(animation.length) || animation.length <= 0.0) {
                finish_animation(animation);
                continue;
            }
            long elapsed_time = now - (animation.start_time + animation.delay);
            if (elapsed_time < 0)
                elapsed_time = 0;
            double scalar = (double) elapsed_time / animation.length;
            animation.done = scalar >= 1;
    
            if (animation.easing != nullptr)
                scalar = animation.easing(scalar);
    
            double diff = (animation.target - animation.start_value) * scalar;
            *animation.value = animation.start_value + diff;
    
            if (animation.relayout)
                wants_to_relayout = true;
            
            if (animation.done) {
                finish_animation(animation);
            }
        }
        
        if (wants_to_relayout) {
            client_layout(app, client);
            handle_mouse_motion(app, client, client->mouse_current_x, client->mouse_current_y);
        }
        
        client->animations.erase(std::remove_if(client->animations.begin(),
                                                client->animations.end(),
                                                [](const ClientAnimation &data) {
                                                    return data.done;
                                                }), client->animations.end());
        client->animations.shrink_to_fit();
    }
    
    {
#ifdef TRACY_ENABLE
        ZoneScopedN("paint");
#endif
        request_refresh(app, client);
    }
    
    {
#ifdef TRACY_ENABLE
        ZoneScopedN("request another frame");
#endif
        timeout->keep_running = client->animations_running > 0;
    }

#ifdef TRACY_ENABLE
    FrameMarkEnd("Animation Paint");
#endif
}

void command_wakeup(App *app, int fd, void *userdata) {
    auto cc = (Subprocess *) userdata;
    std::size_t buffer_size = 131072; // (128 kB).
    char output[buffer_size];
    
    ssize_t read_size = read(fd, output, buffer_size);
    if (read_size == -1) {
        cc->status = CommandStatus::ERROR;
        goto finish;
    } else if (read_size == 0) {
        cc->status = CommandStatus::FINISHED;
        goto finish;
    } else {
        cc->status = CommandStatus::UPDATE;
        cc->output += std::string(output, read_size);
        cc->recent = std::string(output, read_size);
        if (cc->function)
            cc->function(cc);
        return;
    }
    
    finish:
    if (cc->function)
        cc->function(cc);
    cc->kill(false);
}

void command_timeout(App *app, int fd, void *userdata) {
    auto cc = (Subprocess *) userdata;
    cc->status = CommandStatus::TIMEOUT;
    if (cc->function)
        cc->function(cc);
    cc->kill(false);
}

Subprocess *
command_with_client(AppClient *client, const std::string &c, int timeout_in_ms, void (*function)(Subprocess *),
                    void *user_data) {
    int timerfd = 0;
    if (timeout_in_ms != 0) {
        struct itimerspec its;
        timerfd = timerfd_create(CLOCK_MONOTONIC, 0);
        if (timerfd == -1) {
            printf("Error creating timer for command: %s\n", c.c_str());
            return nullptr;
        }
        memset(&its, 0, sizeof(its));
        its.it_value.tv_sec = timeout_in_ms / 1000;
        its.it_value.tv_nsec = (timeout_in_ms % 1000) * 1000000;
        if (timerfd_settime(timerfd, 0, &its, NULL) == -1) {
            printf("Error setting timer for command: %s\n", c.c_str());
            return nullptr;
        }
    }
    
    auto cc = new Subprocess(client->app, c);
    if (timeout_in_ms != 0)
        cc->timeout_fd = timerfd;
    cc->function = function;
    cc->client = client;
    cc->user_data = user_data;
    client->commands.push_back(cc);
    
    poll_descriptor(client->app, cc->outpipe[0], EPOLLIN, command_wakeup, cc, "Command with client: " );
    if (timeout_in_ms != 0) {
        poll_descriptor(client->app, cc->timeout_fd, EPOLLIN, command_timeout, cc, "Timeout with command with client: ");
    }
    return cc;
}

void set_active(AppClient *client, Container *c, bool state) {
    std::vector<Container *> containers;
    containers.push_back(c);
    set_active(client, containers, client->root, state);
}

void clear_data_for(Container *c) {
    auto i = app->data.find(c->uuid);
    if (i == app->data.end())
        return;
    auto udata = i->second;
    if (udata) {
        auto vec = i->second;
        for (auto &item: vec->everything) {
            auto user_data = static_cast<UserData *>(item.data());
            user_data->destroy();
        }
        vec->everything.clear();
        delete i->second;
    }
    app->data.erase(c->uuid);
}

void update_my_projection(void (*function)(glm::mat4, int), GLuint program) {
    if (app->client_being_painted) {
        if (function) {
            function(app->client_being_painted->projection, program);
        }
    }
}


// ======================================================================================================================
// Wayland state
// ======================================================================================================================

static bool wl_debug = getenv("WINBAR_WL_DEBUG") != nullptr;
#define WL_LOG(...) do { if (wl_debug) { fprintf(stderr, "winbar-wl: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

struct WlOutput {
    wl_output *output = nullptr;
    int x = 0, y = 0, width = 0, height = 0, scale = 1, mm_width = 0, mm_height = 0;
};

// Wayland objects of one AppClient (the AppClient itself has no Wayland members).
struct WlSurf {
    AppClient *client = nullptr;
    int x = 0, y = 0, w = 1, h = 1;                 // position on the screen, size in pixels
    wl_surface *surface = nullptr;
    zwlr_layer_surface_v1 *layer = nullptr;
    bool configured = false;
    bool keyboard_exclusive = false;
    bool mapped_once = false;
    cairo_surface_t *image = nullptr;               // client->cr draws into this (w*scale by h*scale pixels, device scale = scale)
    int scale = 1;                                  // integer buffer scale of the surface (HiDPI)
    bool blur = false;                              // ask KWin to blur what is behind the surface
    org_kde_kwin_blur *blur_object = nullptr;
    std::string cursor_name = "left_ptr";
};

static struct {
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    wl_seat *seat = nullptr;
    zwlr_layer_shell_v1 *layer_shell = nullptr;
    wl_data_device_manager *data_manager = nullptr;
    wl_data_device *data_device = nullptr;
    wl_data_source *data_source = nullptr;
    wl_pointer *pointer = nullptr;
    wl_keyboard *keyboard = nullptr;
    std::vector<WlOutput *> outputs;
    xkb_context *xkb = nullptr;
    xkb_keymap *keymap = nullptr;
    xkb_state *state = nullptr;
    uint32_t modifiers = 0;                         // X11-style modifier mask of the keyboard
    int repeat_rate = 25, repeat_delay = 400;
    int repeat_fd = -1;
    uint32_t repeat_key = 0;
    org_kde_kwin_blur_manager *blur_manager = nullptr;
    wl_cursor_theme *cursor_theme = nullptr;
    wl_surface *cursor_surface = nullptr;
    uint32_t pointer_serial = 0, input_serial = 0;
    AppClient *pointer_client = nullptr;            // client under the pointer
    AppClient *keyboard_client = nullptr;           // client with keyboard focus
    bool pointer_on_catcher = false;
    unsigned int next_window_id = 1;
    std::string clipboard;
} W;

// Integer HiDPI: surfaces are drawn at the highest wl_output scale (or WINBAR_WL_SCALE for tests). The widget code keeps
// working in logical pixels; cairo's device scale multiplies them, and the buffer is declared with the same scale.
static int target_scale() {
    static int forced = getenv("WINBAR_WL_SCALE") ? atoi(getenv("WINBAR_WL_SCALE")) : 0;
    if (forced >= 1 && forced <= 4)
        return forced;
    int best = 1;
    for (auto *o: W.outputs)
        best = std::max(best, o->scale);
    return std::min(best, 4);
}

// Defined by the program (src/main_wl.cpp): tells whoever listens that the start menu is shown or hidden.
void menu_visibility_changed(bool visible);

static std::map<AppClient *, WlSurf *> surfs;
static std::map<wl_surface *, AppClient *> by_surface;

static WlSurf *surf_of(AppClient *client) {
    auto it = surfs.find(client);
    return it == surfs.end() ? nullptr : it->second;
}

// ---------- shared memory buffers ----------

struct ShmBuffer {
    wl_buffer *buffer = nullptr;
    void *data = nullptr;
    size_t size = 0;
};

static void buffer_release(void *data, wl_buffer *buffer) {
    auto *b = (ShmBuffer *) data;
    wl_buffer_destroy(buffer);
    if (b->data)
        munmap(b->data, b->size);
    delete b;
}

static const wl_buffer_listener buffer_listener = {buffer_release};

// A new buffer filled from `pixels` (stride = w * 4), or an empty (transparent) one when pixels is null.
static ShmBuffer *make_buffer(int w, int h, const unsigned char *pixels) {
    size_t size = (size_t) w * h * 4;
    int fd = memfd_create("winbar-wl", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) {
        if (fd >= 0) close(fd);
        return nullptr;
    }
    void *data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        return nullptr;
    }
    if (pixels)
        memcpy(data, pixels, size);
    wl_shm_pool *pool = wl_shm_create_pool(W.shm, fd, size);
    auto *b = new ShmBuffer;
    b->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    b->data = data;
    b->size = size;
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    return b;
}

// ======================================================================================================================
// Platform seam (lib/platform.h)
// ======================================================================================================================

void platform_flush(App *app) {
    if (W.display)
        wl_display_flush(W.display);
}

void platform_sync(App *app) {
    if (W.display)
        wl_display_roundtrip(W.display);
}

void platform_focus(App *app, AppClient *client, bool revert_to_parent) {
    // The compositor decides: our menus ask for keyboard focus through layer-shell keyboard interactivity.
}

uint32_t platform_modifier_state(App *app, AppClient *client) {
    return W.modifiers;
}

static void apply_placement(WlSurf *s) {
    if (!s->layer)
        return;
    zwlr_layer_surface_v1_set_size(s->layer, s->w, s->h);
    zwlr_layer_surface_v1_set_margin(s->layer, s->y, 0, 0, s->x);
    wl_surface_commit(s->surface);
}

static void resize_image(WlSurf *s, int w, int h);

void platform_client_configure(App *app, AppClient *client, uint32_t flags, int x, int y, int w, int h) {
    WlSurf *s = surf_of(client);
    if (!s)
        return;
    if (flags & PLATFORM_CONFIGURE_X) s->x = x;
    if (flags & PLATFORM_CONFIGURE_Y) s->y = y;
    if (flags & PLATFORM_CONFIGURE_W) s->w = std::max(1, w);
    if (flags & PLATFORM_CONFIGURE_H) s->h = std::max(1, h);
    client->bounds->x = s->x;
    client->bounds->y = s->y;
    if (flags & (PLATFORM_CONFIGURE_W | PLATFORM_CONFIGURE_H)) {
        client->bounds->w = s->w;
        client->bounds->h = s->h;
        resize_image(s, s->w, s->h);
    }
    apply_placement(s);
}

bool platform_client_global_position(App *app, AppClient *client, int rel_x, int rel_y, int *global_x, int *global_y) {
    WlSurf *s = surf_of(client);
    if (!s)
        return false;
    *global_x = s->x + rel_x;
    *global_y = s->y + rel_y;
    return true;
}

bool platform_client_global_bounds(App *app, AppClient *client, int *x, int *y, int *w, int *h) {
    WlSurf *s = surf_of(client);
    if (!s)
        return false;
    *x = s->x;
    *y = s->y;
    *w = s->w;
    *h = s->h;
    return true;
}

int platform_root_width(App *app) { return (int) app->bounds.w; }

int platform_root_height(App *app) { return (int) app->bounds.h; }

void platform_pointer_ungrab(App *app) {}

void platform_client_set_title(App *app, AppClient *client, const std::string &title, const std::string &icon_name) {}

void platform_client_set_transient_for(App *app, AppClient *child, AppClient *parent) {}

void platform_client_release_cursor(App *app, AppClient *client) {}

// Things the start menu does not need from the compositor yet; each reports "not supported" the way the callers expect.
cairo_surface_t *platform_window_capture_create(App *app, PlatformWindowId window, int width, int height) { return nullptr; }

void platform_window_capture_resize(cairo_surface_t *capture, int width, int height) {}

void platform_drag_register(App *app, const PlatformDragEvents *events) {}

void platform_drag_accept(App *app, AppClient *client) {}

// ======================================================================================================================
// Screens and DPI (replaces lib/dpi.cpp)
// ======================================================================================================================

std::vector<ScreenInformation *> screens;

void update_information_of_all_screens(App *app) {
    for (auto *s: screens)
        delete s;
    screens.clear();
    bool first = true;
    for (auto *o: W.outputs) {
        if (o->width == 0)
            continue;
        auto *s = new ScreenInformation;
        s->is_primary = first;
        s->x = o->x;
        s->y = o->y;
        s->width_in_pixels = o->width;
        s->height_in_pixels = o->height;
        s->width_in_millimeters = o->mm_width;
        s->height_in_millimeters = o->mm_height;
        s->rotation = 0;
        s->status = 0;
        s->dpi_scale = 1;
        s->root_window = 0;
        screens.push_back(s);
        if (first) {
            app->bounds.x = o->x;
            app->bounds.y = o->y;
            app->bounds.w = o->width;
            app->bounds.h = o->height;
        }
        first = false;
    }
}

void dpi_setup(App *app) {
    update_information_of_all_screens(app);
}

// ======================================================================================================================
// Cursor
// ======================================================================================================================

static void apply_cursor(const std::string &name) {
    if (!W.pointer || !W.cursor_theme || !W.cursor_surface)
        return;
    wl_cursor *cursor = wl_cursor_theme_get_cursor(W.cursor_theme, name.c_str());
    if (!cursor)
        cursor = wl_cursor_theme_get_cursor(W.cursor_theme, "left_ptr");
    if (!cursor || cursor->image_count == 0)
        return;
    wl_cursor_image *image = cursor->images[0];
    wl_surface_attach(W.cursor_surface, wl_cursor_image_get_buffer(image), 0, 0);
    wl_surface_damage_buffer(W.cursor_surface, 0, 0, image->width, image->height);
    wl_surface_commit(W.cursor_surface);
    wl_pointer_set_cursor(W.pointer, W.pointer_serial, W.cursor_surface, image->hotspot_x, image->hotspot_y);
}

void set_cursor(App *app, xcb_screen_t *screen, AppClient *client, const std::string &name, uint8_t backup) {
    WlSurf *s = surf_of(client);
    if (!s)
        return;
    std::string wanted = name;
    if (client->cursor_type == XC_sb_h_double_arrow) wanted = "sb_h_double_arrow";
    if (client->cursor_type == XC_sb_v_double_arrow) wanted = "sb_v_double_arrow";
    s->cursor_name = wanted.empty() ? "left_ptr" : wanted;
    if (W.pointer_client == client)
        apply_cursor(s->cursor_name);
}

// ======================================================================================================================
// Clipboard
// ======================================================================================================================

static void source_target(void *, wl_data_source *, const char *) {}

static void source_send(void *, wl_data_source *, const char *mime, int32_t fd) {
    const std::string &text = W.clipboard;
    size_t done = 0;
    while (done < text.size()) {
        ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n <= 0)
            break;
        done += n;
    }
    close(fd);
}

static void source_cancelled(void *, wl_data_source *source) {
    wl_data_source_destroy(source);
    if (W.data_source == source)
        W.data_source = nullptr;
}

static const wl_data_source_listener source_listener = {source_target, source_send, source_cancelled, nullptr, nullptr, nullptr};

void clipboard_set(App *app, std::string text) {
    app->clipboard_content = text;
    W.clipboard = text;
    if (!W.data_manager || !W.data_device)
        return;
    if (W.data_source)
        wl_data_source_destroy(W.data_source);
    W.data_source = wl_data_device_manager_create_data_source(W.data_manager);
    wl_data_source_add_listener(W.data_source, &source_listener, nullptr);
    wl_data_source_offer(W.data_source, "text/plain;charset=utf-8");
    wl_data_source_offer(W.data_source, "text/plain");
    wl_data_source_offer(W.data_source, "UTF8_STRING");
    wl_data_device_set_selection(W.data_device, W.data_source, W.input_serial);
    platform_flush(app);
}

// ======================================================================================================================
// The catcher: a transparent full-screen surface below popups; a click on it closes them (layer-shell has no popup grab)
// ======================================================================================================================

static struct {
    wl_surface *surface = nullptr;
    zwlr_layer_surface_v1 *layer = nullptr;
    bool configured = false;
} catcher;

static void catcher_configure(void *, zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h) {
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (catcher.configured || w == 0 || h == 0)
        return;
    catcher.configured = true;
    // Fully transparent but present: the compositor sends pointer events to a surface with a buffer.
    if (auto *b = make_buffer(w, h, nullptr)) {
        wl_surface_attach(catcher.surface, b->buffer, 0, 0);
        wl_surface_damage_buffer(catcher.surface, 0, 0, w, h);
        wl_surface_commit(catcher.surface);
    }
}

static void catcher_closed(void *, zwlr_layer_surface_v1 *) {}

static const zwlr_layer_surface_v1_listener catcher_listener = {catcher_configure, catcher_closed};

static void catcher_up(App *app) {
    if (catcher.surface)
        return;
    catcher.configured = false;
    catcher.surface = wl_compositor_create_surface(W.compositor);
    catcher.layer = zwlr_layer_shell_v1_get_layer_surface(W.layer_shell, catcher.surface, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                                                          "winbar-dismiss");
    zwlr_layer_surface_v1_add_listener(catcher.layer, &catcher_listener, nullptr);
    zwlr_layer_surface_v1_set_size(catcher.layer, 0, 0);
    zwlr_layer_surface_v1_set_anchor(catcher.layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(catcher.layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(catcher.layer, 0 /* none */);
    wl_surface_commit(catcher.surface);
    wl_display_roundtrip(W.display); // configure arrives, the buffer is attached
    wl_display_roundtrip(W.display); // and the compositor has mapped it below whatever we map next
}

static void catcher_down() {
    if (!catcher.surface)
        return;
    zwlr_layer_surface_v1_destroy(catcher.layer);
    wl_surface_destroy(catcher.surface);
    catcher = {};
    if (W.pointer_on_catcher)
        W.pointer_on_catcher = false;
}

static bool any_popup_open(App *app) {
    for (auto *c: app->clients)
        if (c->popup_info.is_popup && c->popup_info.wants_grab && c->mapped)
            return true;
    return false;
}

// ======================================================================================================================
// Surfaces: client_new / show / hide / close / paint
// ======================================================================================================================

static void resize_image(WlSurf *s, int w, int h) {
    AppClient *client = s->client;
    int scale = target_scale();
    if (s->image && s->scale == scale && cairo_image_surface_get_width(s->image) == w * scale &&
        cairo_image_surface_get_height(s->image) == h * scale)
        return;
    s->scale = scale;
    if (s->surface)
        wl_surface_set_buffer_scale(s->surface, scale);
    if (client->cr) {
        remove_cached_fonts(client->cr);
        cairo_destroy(client->cr);
    }
    if (s->image)
        cairo_surface_destroy(s->image);
    s->image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w * scale, h * scale);
    cairo_surface_set_device_scale(s->image, scale, scale);
    client->cr = cairo_create(s->image);
}

static void layer_configure(void *data, zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h) {
    auto *s = (WlSurf *) data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    s->configured = true;
}

static void layer_closed(void *data, zwlr_layer_surface_v1 *layer) {
    auto *s = (WlSurf *) data;
    WL_LOG("the compositor closed the surface of '%s'", s->client->name.c_str());
    client_close_threaded(s->client->app, s->client);
}

static const zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void destroy_wayland_surface(WlSurf *s) {
    if (s->blur_object) {
        org_kde_kwin_blur_release(s->blur_object);
        s->blur_object = nullptr;
    }
    if (s->layer) {
        zwlr_layer_surface_v1_destroy(s->layer);
        s->layer = nullptr;
    }
    if (s->surface) {
        by_surface.erase(s->surface);
        wl_surface_destroy(s->surface);
        s->surface = nullptr;
    }
    s->configured = false;
    s->mapped_once = false;
    if (W.pointer_client == s->client)
        W.pointer_client = nullptr;
    if (W.keyboard_client == s->client)
        W.keyboard_client = nullptr;
}

AppClient *
client_new(App *app, Settings settings, const std::string &name) {
    if (app == nullptr) {
        printf("App * passed to client_new was nullptr so couldn't make the client\n");
        return nullptr;
    }
    ScreenInformation *primary_screen_info = nullptr;
    for (auto s: screens)
        if (s->is_primary)
            primary_screen_info = s;
    if (!primary_screen_info && !screens.empty())
        primary_screen_info = screens[0];

    AppClient *client = new AppClient();
    init_client(client);
    client->app = app;
    client->name = name;
    client->window = W.next_window_id++;
    client->root->wanted_bounds.w = FILL_SPACE;
    client->root->wanted_bounds.h = FILL_SPACE;
    client->bounds->x = settings.x;
    client->bounds->y = settings.y;
    client->bounds->w = settings.w;
    client->bounds->h = settings.h;
    client->on_close_is_unmap = settings.on_close_is_unmap;
    client->skip_taskbar = settings.skip_taskbar;
    client->window_supports_transparency = settings.window_transparent;
    client->screen_information = primary_screen_info;
    client->creation_time = get_current_time_in_ms();
    client->last_repaint_time = client->creation_time;
    client->should_use_gl = false;
    client->gl_window_created = false;
    client->ctx = new DrawContext; // the GL parts of it are inert in the Wayland build; the font manager is needed

    auto *s = new WlSurf;
    s->client = client;
    s->x = settings.x;
    s->y = settings.y;
    s->w = std::max<int>(1, settings.w);
    s->h = std::max<int>(1, settings.h);
    s->keyboard_exclusive = false; // set by client_show for popups that take input focus
    s->blur = settings.blur;
    surfs[client] = s;
    resize_image(s, s->w, s->h);

    // keyboard: the shared xkb state of the seat (a ClientKeyboard that only carries the pieces the menus use)
    client->keyboard = new ClientKeyboard;
    client->keyboard->ctx = W.xkb;
    client->keyboard->keymap = W.keymap ? xkb_keymap_ref(W.keymap) : nullptr;
    client->keyboard->state = W.keymap ? xkb_state_new(W.keymap) : nullptr;

    set_cursor(app, nullptr, client, "left_ptr", 68);

    app->clients.push_back(client);
    return client;
}

void destroy_client(App *app, AppClient *client) {
    delete client->bounds;
    if (client->auto_delete_root)
        delete client->root;
    if (client->cr)
        cairo_destroy(client->cr);
    if (client->keyboard) {
        if (client->keyboard->state) xkb_state_unref(client->keyboard->state);
        if (client->keyboard->keymap) xkb_keymap_unref(client->keyboard->keymap);
        delete client->keyboard;
        client->keyboard = nullptr;
    }
}

static void present(App *app, AppClient *client) {
    WlSurf *s = surf_of(client);
    if (!s || !s->surface || !s->configured || !s->image)
        return;
    cairo_surface_flush(s->image);
    int w = cairo_image_surface_get_width(s->image);
    int h = cairo_image_surface_get_height(s->image);
    ShmBuffer *b = make_buffer(w, h, cairo_image_surface_get_data(s->image));
    if (!b)
        return;
    wl_surface_attach(s->surface, b->buffer, 0, 0);
    wl_surface_damage_buffer(s->surface, 0, 0, w, h);
    wl_surface_commit(s->surface);
    s->mapped_once = true;
}

void client_paint(App *app, AppClient *client, bool force_repaint) {
    app->client_being_painted = client;
    defer(app->client_being_painted = nullptr);

    if (valid_client(app, client)) {
        if (client->cr && client->root) {
            if (!client->mapped)
                return;
            long current = get_current_time_in_ms();
            client->delta = current - client->last_repaint_time;
            client->last_repaint_time = current;

            cairo_save(client->cr);
            cairo_push_group(client->cr);
            paint_container(app, client, client->root);
            cairo_pop_group_to_source(client->cr);
            cairo_set_operator(client->cr, CAIRO_OPERATOR_SOURCE);
            cairo_paint(client->cr);
            cairo_restore(client->cr);

            if (cairo_status(client->cr) != CAIRO_STATUS_SUCCESS) {
                restart = true;
                app->running = false;
                return;
            }
            present(app, client);
            platform_flush(app);
        }
    }
}

void client_paint(App *app, AppClient *client) {
    client_paint(app, client, false);
}

void client_show(App *app, AppClient *client) {
    if (app == nullptr || !valid_client(app, client))
        return;
    WlSurf *s = surf_of(client);
    if (!s)
        return;
    if (client->mapped && s->surface) {
        client_layout(app, client);
        client_paint(app, client, true);
        return;
    }

    client_layout(app, client);

    bool popup = client->popup_info.is_popup && client->popup_info.wants_grab;
    if (popup)
        catcher_up(app);

    s->keyboard_exclusive = client->popup_info.is_popup && client->popup_info.takes_input_focus;
    s->surface = wl_compositor_create_surface(W.compositor);
    by_surface[s->surface] = client;
    resize_image(s, s->w, s->h); // picks the HiDPI scale now that the surface exists
    wl_surface_set_buffer_scale(s->surface, s->scale); // resize_image returns early when nothing changed
    s->layer = zwlr_layer_shell_v1_get_layer_surface(W.layer_shell, s->surface, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                                                     client->name.c_str());
    zwlr_layer_surface_v1_add_listener(s->layer, &layer_listener, s);
    if (s->blur && W.blur_manager) {
        // the translucent backgrounds of the menus are meant to sit on blurred glass (X11: _KDE_NET_WM_BLUR_BEHIND_REGION)
        s->blur_object = org_kde_kwin_blur_manager_create(W.blur_manager, s->surface);
        org_kde_kwin_blur_set_region(s->blur_object, nullptr);
        org_kde_kwin_blur_commit(s->blur_object);
    }
    zwlr_layer_surface_v1_set_anchor(s->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
    zwlr_layer_surface_v1_set_exclusive_zone(s->layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(s->layer, s->keyboard_exclusive
                                                                   ? 1 /* exclusive */
                                                                   : 0 /* none */);
    zwlr_layer_surface_v1_set_size(s->layer, s->w, s->h);
    zwlr_layer_surface_v1_set_margin(s->layer, s->y, 0, 0, s->x);
    wl_surface_commit(s->surface);

    // wait for the first configure, then draw the first frame (that maps the surface)
    for (int i = 0; i < 20 && !s->configured; i++)
        wl_display_roundtrip(W.display);
    if (!s->configured)
        return;
    client->mapped = true;
    client_paint(app, client, true);
    wl_display_roundtrip(W.display);
    if (client->name == "app_menu")
        menu_visibility_changed(true);
}

void client_hide(App *app, AppClient *client) {
    if (app == nullptr || !valid_client(app, client))
        return;
    WlSurf *s = surf_of(client);
    if (!s)
        return;
    destroy_wayland_surface(s);
    client->mapped = false;
    if (!any_popup_open(app))
        catcher_down();
    platform_flush(app);
}

void client_close(App *app, AppClient *client) {
    if (app == nullptr || !valid_client(app, client))
        return;

    if (client->name == "taskbar" && app->running) {
        client->marked_to_close = false;
        return;
    }

    for (int i = client->commands.size() - 1; i >= 0; i--)
        client->commands[i]->kill(false);
    client->commands.clear();

    if (client->name == "app_menu")
        menu_visibility_changed(false);
    
    if (client->when_closed) {
        client->when_closed(client);
    }

    if (client->cr)
        remove_cached_fonts(client->cr);

    if (client->user_data) {
        auto data = static_cast<UserData *>(client->user_data);
        delete data;
    }

    if (client->popup_info.is_popup) {
        for (auto c: app->clients)
            if (c->child_popup == client) {
                c->child_popup = nullptr;
                if (c->popup_info.is_popup)
                    c->wants_popup_events = true;
            }
    }

    app->timeouts.erase(std::remove_if(app->timeouts.begin(),
                                       app->timeouts.end(),
                                       [client](Timeout *timeout) {
                                           auto *timeout_client = (AppClient *) timeout->client;
                                           bool remove = timeout_client == client;
                                           if (remove) {
                                               close(timeout->file_descriptor);
                                               for (int i = 0; i < client->app->descriptors_being_polled.size(); i++) {
                                                   if (client->app->descriptors_being_polled[i].file_descriptor ==
                                                       timeout->file_descriptor) {
                                                       client->app->descriptors_being_polled.erase(
                                                               client->app->descriptors_being_polled.begin() + i);
                                                       break;
                                                   }
                                               }
                                               delete timeout;
                                           }
                                           return remove;
                                       }), app->timeouts.end());

    client->animations.clear();
    client->animations.shrink_to_fit();

    if (WlSurf *s = surf_of(client)) {
        destroy_wayland_surface(s);
        if (s->image)
            cairo_surface_destroy(s->image);
        s->image = nullptr;
        surfs.erase(client);
        delete s;
    }

    for (int i = 0; i < app->clients.size(); i++) {
        if (app->clients[i]->window == client->window) {
            app->clients.erase(app->clients.begin() + i);
            break;
        }
    }

    // destroy_client frees client->cr, which resize_image/destroy above no longer own
    destroy_client(app, client);
    client->cr = nullptr;

    if (!any_popup_open(app))
        catcher_down();

    app->running = false;
    for (auto c: app->clients)
        app->running = c->keeps_app_running;

    platform_flush(app);
    delete client;
}

bool client_set_position(App *app, AppClient *client, int x, int y) {
    if (!app || !app->running || !client) return false;
    platform_client_configure(app, client, PLATFORM_CONFIGURE_X | PLATFORM_CONFIGURE_Y, x, y, 0, 0);
    return true;
}

bool client_set_size(App *app, AppClient *client, int w, int h) {
    if (!app || !app->running || !client) return false;
    platform_client_configure(app, client, PLATFORM_CONFIGURE_W | PLATFORM_CONFIGURE_H, 0, 0, w, h);
    return true;
}

bool client_set_position_and_size(App *app, AppClient *client, int x, int y, int w, int h) {
    if (!app || !app->running || !client) return false;
    platform_client_configure(app, client, PLATFORM_CONFIGURE_X | PLATFORM_CONFIGURE_Y | PLATFORM_CONFIGURE_W | PLATFORM_CONFIGURE_H, x, y, w, h);
    return true;
}

void handle_configure_notify(App *app, AppClient *client, double x, double y, double w, double h) {
    client->bounds->w = w;
    client->bounds->h = h;
    client->bounds->x = x;
    client->bounds->y = y;
    if (WlSurf *s = surf_of(client))
        resize_image(s, (int) w, (int) h);
    client_layout(app, client);
}

// ======================================================================================================================
// Pointer
// ======================================================================================================================

static int pointer_x = 0, pointer_y = 0;

static void motion_event(App *app, AppClient *client, int x, int y) {
    client->motion_event_x = x;
    client->motion_event_y = y;
    if (client->motion_events_per_second == 0) {
        handle_mouse_motion(app, client, client->motion_event_x, client->motion_event_y);
        request_refresh(app, client);
    } else if (client->motion_event_timeout == nullptr) {
        float fps = client->motion_events_per_second;
        if (fps != 0)
            fps = 1000 / fps;
        client->motion_event_timeout = app_timeout_create(app, client, fps, mouse_motion_timeout, nullptr,
                                                          const_cast<char *>(__PRETTY_FUNCTION__));
        handle_mouse_motion(app, client, client->motion_event_x, client->motion_event_y);
        request_refresh(app, client);
    }
}

static void button_press_event(App *app, AppClient *client, uint32_t detail, int x, int y) {
    if (detail == XCB_BUTTON_INDEX_1)
        client->left_mouse_down = true;
    
    client->mouse_initial_x = x;
    client->mouse_initial_y = y;
    client->mouse_current_x = x;
    client->mouse_current_y = y;
    std::vector<Container *> pierced = pierced_containers(app, client, x, y);
    std::vector<Container *> concerned = concerned_containers(app, client);
    
    // pierced   are ALL the containers under the mouse
    // concerned are all the containers which have concerned state on
    // handle_mouse_button can be the catalyst for sending out when_mouse_down and
    // when_scrolled
    
    std::vector<Container *> mouse_downed;
    
    for (int i = 0; i < pierced.size(); i++) {
        auto p = pierced[i];
        
        // pierced[0] will always be the top or "real" container we are actually
        // clicking on therefore everyone else in the list needs to set
        // receive_events_even_if_obstructed to true to receive events
        if (i != 0 && (!p->receive_events_even_if_obstructed_by_one &&
                       !p->receive_events_even_if_obstructed)) {
            continue;
        }
        if (i != 0) {
            if (p->receive_events_even_if_obstructed) {
            
            } else if (p->receive_events_even_if_obstructed_by_one && p != pierced[0]->parent) {
                continue;
            }
        }
        
        p->state.concerned = true;// Make sure this container is concerned
        
        // Check if its a scroll event and call when_scrolled if so
        if (detail >= 4 && detail <= 7) {
            if (!app->attempted_to_verify_if_raw_scroll_available) {
                app->attempted_to_verify_if_raw_scroll_available = true;
                app_timeout_create(app, client, 30, [](App *app, AppClient *, Timeout *, void *) {
                    app->raw_scroll_available = app->has_seen_raw_scroll;
                }, nullptr, "attempt to verify if raw scrolls are happening");
            }
            if (!app->raw_scroll_available) {
                if (p->when_fine_scrolled || app->wayland) {
                    if (detail == 4 || detail == 5) {
                        if (app->wayland && p->when_fine_scrolled) {
                            p->when_fine_scrolled(client, client->cr, p, 0,
                                                  detail == 4 ? 1 * 12 * 3 * config->dpi : -1 * 12 * 3 * config->dpi,
                                                  false);
                        } else if (p->when_fine_scrolled) {
                            p->when_fine_scrolled(client, client->cr, p, 0,
                                                  detail == 4 ? 1 * 12 * 3 * config->dpi : -1 * 12 * 3 * config->dpi,
                                                  false);
                        }
                    } else {
                        if (app->wayland && p->when_fine_scrolled) {
                            p->when_fine_scrolled(client, client->cr, p,
                                                  detail == 6 ? 1 * 12 * 3 * config->dpi : -1 * 12 * 3 * config->dpi,
                                                  0, false);
                        } else if (p->when_scrolled) {
                            p->when_fine_scrolled(client, client->cr, p,
                                             detail == 6 ? 1 * 12 * 3 * config->dpi : -1 * 12 * 3 * config->dpi, 0, false);
                        }
                    }
                }
                handle_mouse_motion(app, client, x, y);
            }
            continue;
        }
        
        if (detail != XCB_BUTTON_INDEX_1 && detail != XCB_BUTTON_INDEX_2 &&
            detail != XCB_BUTTON_INDEX_3) {
            continue;
        }
        
        // Update state and call when_mouse_down
        p->state.mouse_hovering =
                true;// If this container is pressed then clearly we are hovered as well
        p->state.mouse_pressing = true;
        p->state.mouse_button_pressed = detail;
        
        if (p->when_mouse_down || p->when_key_event) {
            mouse_downed.push_back(p);
            if (p->when_mouse_down) {
                p->when_mouse_down(client, client->cr, p);
            }
        }
    }
    set_active(client, mouse_downed, client->root, false);
}

static void button_release_event(App *app, AppClient *client, uint32_t detail, int x, int y) {
    if (detail != XCB_BUTTON_INDEX_1 && detail != XCB_BUTTON_INDEX_2 && detail != XCB_BUTTON_INDEX_3)
        return;
    if (detail == XCB_BUTTON_INDEX_1)
        client->left_mouse_down = false;
    
    client->mouse_current_x = x;
    client->mouse_current_y = y;
    std::vector<Container *> concerned = concerned_containers(app, client);
    std::vector<Container *> pierced = pierced_containers(app, client, x, y);
    
    // pierced   are ALL the containers under the mouse
    // concerned are all the containers which have concerned state on
    // handle_mouse_button_release can be the catalyst for sending out
    // when_mouse_up, when_drag_end, and_when_clicked
    
    for (int i = 0; i < concerned.size(); i++) {
        auto c = concerned[i];
        std::weak_ptr<bool> still_alive = c->lifetime;
        bool p = is_pierced(c, pierced);
        
        if (c->when_mouse_leaves_container && !p) {
            c->when_mouse_leaves_container(client, client->cr, c);
        }
        if (!still_alive.lock())
            continue;
        
        if (c->when_drag_end) {
            if (c->state.mouse_dragging) {
                c->when_drag_end(client, client->cr, c);
            }
        }
        if (!still_alive.lock())
            continue;
        
        if (c->when_clicked) {
            if (c->when_drag_end_is_click && c->state.mouse_dragging && p) {
                c->when_clicked(client, client->cr, c);
            } else if ((!c->state.mouse_dragging)) {
                c->when_clicked(client, client->cr, c);
            }
        }
        if (!still_alive.lock())
            continue;
        
        // TODO: when_clicked could've delete'd 'c' so recheck for it
        c->state.mouse_pressing = false;
        c->state.mouse_dragging = false;
        c->state.mouse_hovering = p;
        c->state.concerned = p;
        if (c->name == "asdfasdfasdf")
            c->name = "";
    }
    
    handle_mouse_motion(app, client, x, y);
}

static void enter_event(App *app, AppClient *client, int x, int y) {
    client->inside = true;
    handle_mouse_motion(app, client, x, y);
}

static void leave_event(App *app, AppClient *client) {
    int x = client->mouse_current_x, y = client->mouse_current_y;
    client->inside = false;
    
    client->mouse_current_x = x;
    client->mouse_current_y = y;
    client->motion_event_x = x;
    client->motion_event_y = y;
    client->previous_x = -1;
    client->previous_y = -1;
    std::vector<Container *> concerned = concerned_containers(app, client);
    
    handle_mouse_motion(app, client, client->motion_event_x, client->motion_event_y);
    
    // pierced   are ALL the containers under the mouse
    // concerned are all the containers which have concerned state on
    // handle_mouse_leave_notify can be the catalyst for sending out
    // when_mouse_leaves_container
    for (int i = 0; i < concerned.size(); i++) {
        auto c = concerned[i];
        
        if (!c->state.mouse_pressing) {
            c->state.reset();
            if (c->when_mouse_leaves_container) {
                c->when_mouse_leaves_container(client, client->cr, c);
            }
        }
    }
}

static void pointer_enter(void *, wl_pointer *, uint32_t serial, wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    App *a = app;
    W.pointer_serial = serial;
    W.input_serial = serial;
    pointer_x = wl_fixed_to_int(sx);
    pointer_y = wl_fixed_to_int(sy);
    if (catcher.surface && surface == catcher.surface) {
        W.pointer_on_catcher = true;
        W.pointer_client = nullptr;
        return;
    }
    W.pointer_on_catcher = false;
    auto it = by_surface.find(surface);
    WL_LOG("pointer enter: '%s' at %d,%d", it != by_surface.end() ? it->second->name.c_str() : "?", pointer_x, pointer_y);
    if (it == by_surface.end() || !valid_client(a, it->second))
        return;
    W.pointer_client = it->second;
    if (WlSurf *s = surf_of(W.pointer_client))
        apply_cursor(s->cursor_name);
    enter_event(a, W.pointer_client, pointer_x, pointer_y);
    request_refresh(a, W.pointer_client);
}

static void pointer_leave(void *, wl_pointer *, uint32_t serial, wl_surface *surface) {
    App *a = app;
    W.input_serial = serial;
    if (catcher.surface && surface == catcher.surface) {
        W.pointer_on_catcher = false;
        return;
    }
    AppClient *client = W.pointer_client;
    W.pointer_client = nullptr;
    if (client && valid_client(a, client)) {
        leave_event(a, client);
        request_refresh(a, client);
    }
}

static void pointer_motion(void *, wl_pointer *, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    App *a = app;
    pointer_x = wl_fixed_to_int(sx);
    pointer_y = wl_fixed_to_int(sy);
    if (W.pointer_client && valid_client(a, W.pointer_client))
        motion_event(a, W.pointer_client, pointer_x, pointer_y);
}

static void pointer_button(void *, wl_pointer *, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    App *a = app;
    W.input_serial = serial;
    uint32_t detail = button == BTN_LEFT ? 1 : button == BTN_MIDDLE ? 2 : button == BTN_RIGHT ? 3 : 0;
    if (W.pointer_on_catcher) {
        // a click outside every popup closes the popups (what the X11 root grab did)
        WL_LOG("click on the catcher: closing popups");
        if (state == WL_POINTER_BUTTON_STATE_PRESSED)
            for (auto *c: a->clients)
                if (c->popup_info.is_popup)
                    client_close_threaded(a, c);
        return;
    }
    AppClient *client = W.pointer_client;
    if (!client || !valid_client(a, client) || detail == 0)
        return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED)
        button_press_event(a, client, detail, pointer_x, pointer_y);
    else
        button_release_event(a, client, detail, pointer_x, pointer_y);
    request_refresh(a, client);
}

static void pointer_axis(void *, wl_pointer *, uint32_t time, uint32_t axis, wl_fixed_t value) {
    App *a = app;
    double v = wl_fixed_to_double(value) * 2.4; // one wheel notch is 15 units here and 36 in Winbar's X11 engine
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
        deliver_fine_scroll_event(a, 0, (int) v, false);
    else
        deliver_fine_scroll_event(a, (int) v, 0, false);
}

static void pointer_frame(void *, wl_pointer *) {}
static void pointer_axis_source(void *, wl_pointer *, uint32_t) {}
static void pointer_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void pointer_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}

static const wl_pointer_listener pointer_listener = {
        pointer_enter, pointer_leave, pointer_motion, pointer_button, pointer_axis,
        pointer_frame, pointer_axis_source, pointer_axis_stop, pointer_axis_discrete, nullptr, nullptr};

// ======================================================================================================================
// Keyboard
// ======================================================================================================================

static void send_key_wl(App *app, AppClient *client, uint32_t keycode, xkb_key_direction direction) {
    if (!client->keyboard || !client->keyboard->state)
        return;
    xkb_state *state = W.state ? W.state : client->keyboard->state;
    xkb_keysym_t keysym = xkb_state_key_get_one_sym(state, keycode);
    char key_character[64];
    xkb_state_key_get_utf8(state, keycode, key_character, sizeof(key_character));
    if (is_control(key_character))
        send_key_actual(app, client, client->root, false, keysym, key_character, (uint16_t) W.modifiers, direction);
    else
        send_key_actual(app, client, client->root, true, keysym, key_character, (uint16_t) W.modifiers, direction);
    request_refresh(app, client, direction == XKB_KEY_DOWN);
}

static void repeat_stop() {
    if (W.repeat_fd >= 0) {
        struct itimerspec off = {};
        timerfd_settime(W.repeat_fd, 0, &off, nullptr);
    }
    W.repeat_key = 0;
}

static void repeat_wakeup(App *app, int fd, void *) {
    uint64_t expirations;
    if (read(fd, &expirations, sizeof expirations) < 0)
        return;
    if (W.repeat_key && W.keyboard_client && valid_client(app, W.keyboard_client))
        for (uint64_t i = 0; i < expirations && i < 4; i++)
            send_key_wl(app, W.keyboard_client, W.repeat_key + 8, XKB_KEY_DOWN);
}

static void keyboard_keymap(void *, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    void *map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return;
    xkb_keymap *keymap = xkb_keymap_new_from_string(W.xkb, (const char *) map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!keymap)
        return;
    if (W.state) xkb_state_unref(W.state);
    if (W.keymap) xkb_keymap_unref(W.keymap);
    W.keymap = keymap;
    W.state = xkb_state_new(keymap);
}

static void keyboard_enter(void *, wl_keyboard *, uint32_t serial, wl_surface *surface, wl_array *keys) {
    W.input_serial = serial;
    auto it = by_surface.find(surface);
    if (it != by_surface.end())
        W.keyboard_client = it->second;
    WL_LOG("keyboard enter: '%s'", it != by_surface.end() ? it->second->name.c_str() : "?");
}

static void keyboard_leave(void *, wl_keyboard *, uint32_t serial, wl_surface *surface) {
    App *a = app;
    W.input_serial = serial;
    repeat_stop();
    auto it = by_surface.find(surface);
    AppClient *client = it == by_surface.end() ? nullptr : it->second;
    if (W.keyboard_client == client)
        W.keyboard_client = nullptr;
    WL_LOG("keyboard leave: '%s'", client ? client->name.c_str() : "?");
    if (!client || !valid_client(a, client))
        return;
    // what XCB_FOCUS_OUT did: a popup that lost the focus goes away
    if (client->child_popup) {
        if (!client->child_popup->popup_info.is_popup)
            client_close_threaded(a, client);
    } else if (client->popup_info.is_popup) {
        if (client->popup_info.close_on_focus_out)
            client_close_threaded(a, client);
        AppClient *parent_client = nullptr;
        for (auto c: a->clients)
            if (c->child_popup == client)
                parent_client = c;
        if (parent_client && parent_client->popup_info.is_popup && parent_client->popup_info.close_on_focus_out)
            client_close_threaded(a, parent_client);
    }
}

static void keyboard_key(void *, wl_keyboard *, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    App *a = app;
    W.input_serial = serial;
    AppClient *client = W.keyboard_client;
    if (!client || !valid_client(a, client) || !W.state)
        return;
    uint32_t keycode = key + 8;
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        send_key_wl(a, client, keycode, XKB_KEY_DOWN);
        if (W.keymap && xkb_keymap_key_repeats(W.keymap, keycode) && W.repeat_rate > 0) {
            if (W.repeat_fd < 0) {
                W.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
                poll_descriptor(a, W.repeat_fd, POLLIN, repeat_wakeup, nullptr, "key repeat");
            }
            struct itimerspec spec = {};
            spec.it_value.tv_sec = W.repeat_delay / 1000;
            spec.it_value.tv_nsec = (W.repeat_delay % 1000) * 1000000L;
            spec.it_interval.tv_sec = 0;
            spec.it_interval.tv_nsec = 1000000000L / W.repeat_rate;
            timerfd_settime(W.repeat_fd, 0, &spec, nullptr);
            W.repeat_key = key;
        }
    } else {
        if (W.repeat_key == key)
            repeat_stop();
        send_key_wl(a, client, keycode, XKB_KEY_UP);
    }
}

static void keyboard_modifiers(void *, wl_keyboard *, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    W.input_serial = serial;
    if (!W.state)
        return;
    xkb_state_update_mask(W.state, depressed, latched, locked, 0, 0, group);
    // the mask in the bit layout of X11: shift 1, lock 2, control 4, alt 8, ... (the standard keymaps use the same bits)
    W.modifiers = xkb_state_serialize_mods(W.state, XKB_STATE_MODS_EFFECTIVE);
}

static void keyboard_repeat_info(void *, wl_keyboard *, int32_t rate, int32_t delay) {
    W.repeat_rate = rate;
    W.repeat_delay = delay;
}

static const wl_keyboard_listener keyboard_listener = {keyboard_keymap, keyboard_enter, keyboard_leave, keyboard_key,
                                                       keyboard_modifiers, keyboard_repeat_info};

// ---------- seat, outputs, registry ----------

static void seat_capabilities(void *, wl_seat *seat, uint32_t caps) {
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !W.pointer) {
        W.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(W.pointer, &pointer_listener, nullptr);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !W.keyboard) {
        W.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(W.keyboard, &keyboard_listener, nullptr);
    }
}

static void seat_name(void *, wl_seat *, const char *) {}

static const wl_seat_listener seat_listener = {seat_capabilities, seat_name};

static void output_geometry(void *data, wl_output *, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t, const char *, const char *, int32_t) {
    auto *o = (WlOutput *) data;
    o->x = x;
    o->y = y;
    o->mm_width = pw;
    o->mm_height = ph;
}

static void output_mode(void *data, wl_output *, uint32_t flags, int32_t w, int32_t h, int32_t) {
    auto *o = (WlOutput *) data;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        o->width = w;
        o->height = h;
    }
}

static void output_done(void *, wl_output *) {}
static void output_scale(void *data, wl_output *, int32_t scale) { ((WlOutput *) data)->scale = scale; }

static const wl_output_listener output_listener = {output_geometry, output_mode, output_done, output_scale, nullptr, nullptr};

static void registry_global(void *, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
    if (!strcmp(interface, wl_compositor_interface.name)) {
        W.compositor = (wl_compositor *) wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 4u));
    } else if (!strcmp(interface, wl_shm_interface.name)) {
        W.shm = (wl_shm *) wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (!strcmp(interface, wl_seat_interface.name)) {
        W.seat = (wl_seat *) wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u));
        wl_seat_add_listener(W.seat, &seat_listener, nullptr);
    } else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name)) {
        W.layer_shell = (zwlr_layer_shell_v1 *) wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, std::min(version, 4u));
    } else if (!strcmp(interface, org_kde_kwin_blur_manager_interface.name)) {
        W.blur_manager = (org_kde_kwin_blur_manager *) wl_registry_bind(registry, name, &org_kde_kwin_blur_manager_interface, 1);
    } else if (!strcmp(interface, wl_data_device_manager_interface.name)) {
        W.data_manager = (wl_data_device_manager *) wl_registry_bind(registry, name, &wl_data_device_manager_interface, std::min(version, 3u));
    } else if (!strcmp(interface, wl_output_interface.name)) {
        auto *o = new WlOutput;
        o->output = (wl_output *) wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 2u));
        wl_output_add_listener(o->output, &output_listener, o);
        W.outputs.push_back(o);
    }
}

static void registry_remove(void *, wl_registry *, uint32_t) {}

static const wl_registry_listener registry_listener = {registry_global, registry_remove};

// ======================================================================================================================
// App
// ======================================================================================================================

App *app_new() {
    W.display = wl_display_connect(nullptr);
    if (!W.display) {
        fprintf(stderr, "winbar-wl: cannot connect to the Wayland display (WAYLAND_DISPLAY is %s)\n",
                getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "not set");
        return nullptr;
    }
    W.registry = wl_display_get_registry(W.display);
    wl_registry_add_listener(W.registry, &registry_listener, nullptr);
    wl_display_roundtrip(W.display);
    wl_display_roundtrip(W.display); // outputs report their mode after they are bound
    if (!W.compositor || !W.shm || !W.layer_shell || !W.seat) {
        fprintf(stderr, "winbar-wl: the compositor lacks wl_compositor, wl_shm, wl_seat or wlr-layer-shell\n");
        return nullptr;
    }
    if (W.data_manager && W.seat)
        W.data_device = wl_data_device_manager_get_data_device(W.data_manager, W.seat);
    W.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    wl_display_roundtrip(W.display); // seat capabilities, keymap

    W.cursor_theme = wl_cursor_theme_load(nullptr, 24, W.shm);
    W.cursor_surface = wl_compositor_create_surface(W.compositor);

    App *a = new App;
    a->wayland = true;
    a->on_kde = 1;
    a->running = true;
    a->creation_time = get_current_time_in_ms();
    a->current = a->creation_time;
    update_information_of_all_screens(a);
    return a;
}

void app_main(App *app) {
    if (app == nullptr) {
        printf("App * passed to app_main was nullptr so couldn't run\n");
        return;
    }

    const int MAX_FDS = 1000;
    pollfd fds[MAX_FDS];

    app->running = true;
    while (app->running) {
        memset(fds, 0, sizeof(fds));
        int count = std::min<int>(app->descriptors_being_polled.size(), MAX_FDS - 1);
        for (int i = 0; i < count; i++) {
            fds[i].fd = app->descriptors_being_polled[i].file_descriptor;
            fds[i].events = POLLIN | POLLPRI;
        }
        // the Wayland connection is the last descriptor
        while (wl_display_prepare_read(W.display) != 0)
            wl_display_dispatch_pending(W.display);
        wl_display_flush(W.display);
        fds[count].fd = wl_display_get_fd(W.display);
        fds[count].events = POLLIN;

        int num_ready = poll(fds, count + 1, -1);
        if (num_ready < 0) {
            wl_display_cancel_read(W.display);
            if (errno == EINTR)
                continue;
            perror("poll");
            exit(1);
        }

        std::lock_guard m(app->running_mutex);
        app->loop++;
        app->current = get_current_time_in_ms();

        if (fds[count].revents & POLLIN) {
            if (wl_display_read_events(W.display) < 0) {
                fprintf(stderr, "winbar-wl: lost the connection to the compositor\n");
                break;
            }
        } else {
            wl_display_cancel_read(W.display);
        }
        {
            std::lock_guard lock(app->thread_mutex);
            wl_display_dispatch_pending(W.display);
        }

        for (int i = count - 1; i >= 0; i--) {
            if (fds[i].revents & (POLLIN | POLLPRI)) {
                for (int x = app->descriptors_being_polled.size() - 1; x >= 0; x--) {
                    auto polled = &app->descriptors_being_polled[x];
                    if (fds[i].fd == polled->file_descriptor) {
                        if (polled->function)
                            polled->function(app, polled->file_descriptor, polled->user_data);
                        break;
                    }
                }
            }
        }

        for (int i = app->clients.size() - 1; i >= 0; i--) {
            AppClient *client = app->clients[i];
            if (client->marked_to_close) {
                client_close(app, client);
                break;
            }
        }
    }

    for (int i = app->clients.size() - 1; i >= 0; i--)
        client_close(app, app->clients[i]);
}

void app_clean(App *app) {
    for (auto handler: app->handlers)
        delete handler;
    auto &data = app->data;
    for (auto it = data.begin(); it != data.end();) {
        auto &vec = it->second;
        for (auto &item: vec->everything) {
            auto user_data = static_cast<UserData *>(item.data());
            user_data->destroy();
        }
        vec->everything.clear();
        delete it->second;
        it = data.erase(it);
    }
    cleanup_cached_fonts();
    for (auto t: app->timeouts) {
        for (int i = 0; i < app->descriptors_being_polled.size(); i++) {
            if (app->descriptors_being_polled[i].file_descriptor == t->file_descriptor) {
                app->descriptors_being_polled.erase(app->descriptors_being_polled.begin() + i);
                break;
            }
        }
        close(t->file_descriptor);
        delete t;
    }
    app->timeouts.clear();
    app->descriptors_being_polled.clear();
    if (W.display) {
        wl_display_flush(W.display);
        wl_display_disconnect(W.display);
        W.display = nullptr;
    }
}

// Programs asking about the desktops of the X11 engine get one desktop on Wayland.
int desktops_current(App *app) { return 0; }
int desktops_count(App *app) { return 1; }
void desktops_change(App *app, long desktop_index) {}
