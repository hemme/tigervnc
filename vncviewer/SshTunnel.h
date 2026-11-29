/* This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 * 
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#ifndef __SSHTUNNEL_H__
#define __SSHTUNNEL_H__

#include <string>

// An SSH local port forward to the VNC server, started by the connection
// dialog's "Tunnel the VNC connection through SSH" option. ssh runs in a
// console of its own (so that it can ask for passwords) and is kept alive
// for as long as the viewer needs the tunnel.
class SshTunnel {
public:
  // Makes sure the server's port is forwarded from a local one and returns
  // the local port. ssh is started if needed, but not restarted once it has
  // failed; shutdown() is needed for that. Throws std::exception if the
  // tunnel cannot be used.
  static int establish(const char* username, const char* host, int remotePort);

  // True whilst ssh is running, i.e. the tunnel may still come up
  static bool running();

  // Why ssh gave up, or an empty string if it hasn't (or said nothing)
  static std::string failureReason();

  // Terminates ssh and forgets about the tunnel
  static void shutdown();
};

#ifndef WIN32
// Only implemented on Windows; other platforms tunnel with "via" instead
inline int SshTunnel::establish(const char*, const char*, int) { return 0; }
inline bool SshTunnel::running() { return false; }
inline std::string SshTunnel::failureReason() { return std::string(); }
inline void SshTunnel::shutdown() {}
#endif

#endif
