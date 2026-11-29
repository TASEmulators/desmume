/*
	Copyright (C) 2026 DeSmuME team

	This file is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 2 of the License, or
	(at your option) any later version.

	This file is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with the this software.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "wgpu_display_linux.h"

#if defined(ENABLE_WGPU)

#include "wgpu_present_linux.h"
#include "wgpu_upscaler_linux.h"

WGPULinuxDisplay::WGPULinuxDisplay()
{
	this->active = false;
	this->_window = NULL;
	this->_wayland = false;
	this->_x11Child = false;
	this->_instanceBackends = 0;
	this->_useOutputFilterPending = false;
	this->_upscalerPending = WGPUPresentUpscaler_Off;
}

WGPULinuxDisplay::~WGPULinuxDisplay()
{
	this->kill();
}

bool WGPULinuxDisplay::beginX11(void *display, unsigned long window, uint32_t instanceBackends)
{
	if ( (this->_window != NULL) && !this->_wayland && !this->_x11Child &&
		 static_cast<LinuxX11PresentWindow *>(this->_window)->matches((Display *)display, window) &&
		 (this->_instanceBackends == instanceBackends) &&
		 this->_present.isReady() )
	{
		this->active = true;
		return true;
	}

	this->kill();

	if ( (display == NULL) || (window == 0) )
	{
		return false;
	}

	this->_window = new LinuxX11PresentWindow((Display *)display, window);
	this->_wayland = false;
	this->_x11Child = false;
	this->_instanceBackends = instanceBackends;

	if (!this->_present.begin(this->_window, instanceBackends))
	{
		// Release whatever begin() created before it gave up (see beginX11Child).
		this->_present.kill();
		delete this->_window;
		this->_window = NULL;
		this->active = false;
		return false;
	}

	// The GPU filters are WGSL carried in the GResource bundle; handing the
	// source over here keeps the present layer free of GTK and GIO. Nothing is
	// compiled yet: the chain of the selected filter is built the first time a
	// frame is presented with it selected.
	this->_present.setUpscalerShaderSource(WGPUCreateLinuxUpscalerShaderSource());
	this->_present.setUpscaler(this->_upscalerPending);

	this->active = true;

	return true;
}

bool WGPULinuxDisplay::beginX11Child(void *display, unsigned long parent,
									int x, int y, uint32_t instanceBackends)
{
	if ( (this->_window != NULL) && !this->_wayland && this->_x11Child &&
		 static_cast<LinuxX11PresentWindow *>(this->_window)->matchesParent(
			 (Display *)display, parent) &&
		 (this->_instanceBackends == instanceBackends) &&
		 this->_present.isReady() )
	{
		this->active = true;
		this->setClientPosition(x, y);
		return true;
	}

	this->kill();

	if ( (display == NULL) || (parent == 0) )
	{
		return false;
	}

	LinuxX11PresentWindow *window =
		new LinuxX11PresentWindow((Display *)display, parent, x, y);
	if (!window->isAlive())
	{
		delete window;
		return false;
	}

	this->_window = window;
	this->_wayland = false;
	this->_x11Child = true;
	this->_instanceBackends = instanceBackends;

	if (!this->_present.begin(window, instanceBackends))
	{
		// begin() may have created an instance/device before it discovered that
		// the adapter cannot present to this window; release them so a retry
		// (another backend, another surface) starts from a clean slate.
		this->_present.kill();
		delete this->_window;
		this->_window = NULL;
		this->active = false;
		return false;
	}

	this->_present.setUpscalerShaderSource(WGPUCreateLinuxUpscalerShaderSource());
	this->_present.setUpscaler(this->_upscalerPending);
	this->active = true;
	return true;
}

bool WGPULinuxDisplay::beginWayland(void *display, void *surface, int x, int y, uint32_t instanceBackends)
{
	if ( (this->_window != NULL) && this->_wayland &&
		 static_cast<LinuxWaylandPresentWindow *>(this->_window)->matches(display, surface) &&
		 (this->_instanceBackends == instanceBackends) &&
		 this->_present.isReady() )
	{
		this->active = true;
		return true;
	}

	this->kill();

	if ( (display == NULL) || (surface == NULL) )
	{
		return false;
	}

	LinuxWaylandPresentWindow *window = new LinuxWaylandPresentWindow(display, surface, x, y);
	this->_window = window;
	this->_wayland = true;
	this->_x11Child = false;
	this->_instanceBackends = instanceBackends;

	if (!this->_present.begin(window, instanceBackends))
	{
		// begin() may have created an instance/device before it discovered that
		// the adapter cannot present to this window; release them so a retry
		// (another backend, another surface) starts from a clean slate.
		this->_present.kill();
		delete this->_window;
		this->_window = NULL;
		this->active = false;
		return false;
	}

	// See beginX11(): source first, then the chain that is pending.
	this->_present.setUpscalerShaderSource(WGPUCreateLinuxUpscalerShaderSource());
	this->_present.setUpscaler(this->_upscalerPending);

	this->active = true;

	return true;
}

void WGPULinuxDisplay::kill()
{
	this->active = false;

	this->_present.kill();

	if (this->_window != NULL)
	{
		delete this->_window;
		this->_window = NULL;
	}

	this->_instanceBackends = 0;
	this->_wayland = false;
	this->_x11Child = false;
}

void WGPULinuxDisplay::setClientSize(int width, int height, int scale)
{
	if (this->_window == NULL)
	{
		return;
	}

	// The adapter decides what to do with it: Wayland sizes its subsurface,
	// while an X11 child resizes the native child window.
	this->_window->setClientSize(width, height, scale);
}

void WGPULinuxDisplay::setClientPosition(int x, int y)
{
	if (this->_window == NULL)
	{
		return;
	}

	this->_window->setClientPosition(x, y);
}

void WGPULinuxDisplay::setVisible(bool visible)
{
	if (this->_window == NULL)
	{
		return;
	}

	this->_window->setVisible(visible);
}

void WGPULinuxDisplay::setvsync(bool vsync)
{
	this->_present.setvsync(vsync);
}

void WGPULinuxDisplay::setUseOutputFilter(bool theState)
{
	this->_useOutputFilterPending = theState;
	this->_present.setUseOutputFilter(theState);
}

bool WGPULinuxDisplay::useOutputFilter()
{
	return this->_useOutputFilterPending;
}

void WGPULinuxDisplay::setUpscaler(int upscaler)
{
	this->_upscalerPending = upscaler;
	this->_present.setUpscaler(upscaler);
}

int WGPULinuxDisplay::upscaler()
{
	return this->_upscalerPending;
}

bool WGPULinuxDisplay::upscalerCompiled()
{
	return this->_present.upscalerCompiled();
}

bool WGPULinuxDisplay::present(const u32 *pixels, int width, int height,
							   const WGPUPresentRect *srcRects, const WGPUPresentRect *dstRects,
							   const WGPUPresentRect *gapRect, int rotation, u32 gapColor,
							   const WGPUPresentOverlay *overlay)
{
	if ( (this->_window == NULL) || !this->_present.isReady() )
	{
		return false;
	}

	return this->_present.present(pixels, width, height, srcRects, dstRects, gapRect,
	                              rotation, (uint32_t)gapColor, overlay);
}

void *WGPULinuxDisplay::instance() const
{
	return this->_present.instance();
}

void *WGPULinuxDisplay::device() const
{
	return this->_present.device();
}

void *WGPULinuxDisplay::queue() const
{
	return this->_present.queue();
}

#else

// WebGPU is optional. Keep the class linkable on configurations without
// wgpu-native so the GTK frontend does not need its own #ifdefs everywhere.

WGPULinuxDisplay::WGPULinuxDisplay()
{
	this->active = false;
	this->_window = NULL;
	this->_wayland = false;
	this->_x11Child = false;
	this->_instanceBackends = 0;
	this->_useOutputFilterPending = false;
	this->_upscalerPending = WGPUPresentUpscaler_Off;
}

WGPULinuxDisplay::~WGPULinuxDisplay() {}

bool WGPULinuxDisplay::beginX11(void *, unsigned long, uint32_t) { return false; }
bool WGPULinuxDisplay::beginX11Child(void *, unsigned long, int, int, uint32_t) { return false; }
bool WGPULinuxDisplay::beginWayland(void *, void *, int, int, uint32_t) { return false; }
void WGPULinuxDisplay::kill() {}
void WGPULinuxDisplay::setClientSize(int, int, int) {}
void WGPULinuxDisplay::setClientPosition(int, int) {}
void WGPULinuxDisplay::setVisible(bool) {}
void WGPULinuxDisplay::setvsync(bool) {}
void WGPULinuxDisplay::setUseOutputFilter(bool theState) { this->_useOutputFilterPending = theState; }
bool WGPULinuxDisplay::useOutputFilter() { return this->_useOutputFilterPending; }
void WGPULinuxDisplay::setUpscaler(int upscaler) { this->_upscalerPending = upscaler; }
int WGPULinuxDisplay::upscaler() { return this->_upscalerPending; }
bool WGPULinuxDisplay::upscalerCompiled() { return false; }

bool WGPULinuxDisplay::present(const u32*, int, int, const WGPUPresentRect*,
							   const WGPUPresentRect*, const WGPUPresentRect*, int, u32,
							   const WGPUPresentOverlay*)
{
	return false;
}

void *WGPULinuxDisplay::instance() const { return NULL; }
void *WGPULinuxDisplay::device() const { return NULL; }
void *WGPULinuxDisplay::queue() const { return NULL; }

#endif
