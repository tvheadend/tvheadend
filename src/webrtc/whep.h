/*
 *  tvheadend, WHEP (WebRTC-HTTP Egress Protocol) server
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef WHEP_H_
#define WHEP_H_

/* Registers the /whep/... HTTP paths; the HTTP server must be initialised */
void whep_init(void);

/* Registers GET /whep/player (browser test page) */
void whep_player_init(void);

struct http_connection;

/* OPTIONS on /whep/...: the ICE servers as Link headers (draft-ietf-wish-whep) */
int whep_http_options(struct http_connection *hc);

/* Tears down all sessions; must not be called with global_lock held */
void whep_done(void);

#endif /* WHEP_H_ */
