/*
	Adrenaline
	Copyright (C) 2026, Adrenaline contributors

	This program is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef __M4VDEC_H__
#define __M4VDEC_H__

#include "main.h"

/*
 * Serve a request of the PSP's Media Engine for its MPEG-4 Part 2 decoder,
 * which ScePspemu has none of, with the Vita's.
 *
 * Returns whether the request was one, with its answer in response: such a
 * request must be answered here and never reach ScePspemu, which stops on a
 * fatal error at the sight of it.
 */
int  M4vdecServe(const SceKermitRequest *request, uint64_t *response);

void M4vdecTerm(void);

#endif
