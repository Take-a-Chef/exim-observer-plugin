/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OBSERVER_COMPAT_H
#define OBSERVER_COMPAT_H
#if !defined(OBSERVER_EXIM_VERSION) || OBSERVER_EXIM_VERSION < 410002
#error "Exim 4.100.2 or newer is required"
#endif
/* Native DEBUG(load) casts away const; is_debug itself accepts const. */
#define OBSERVER_DEBUG if (ANY_DEBUG && is_debug(CUS "load"))
#endif
