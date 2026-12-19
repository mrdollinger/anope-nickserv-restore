/* ns_restore.cpp - Re-identify users who reconnect right after the IRCd restarts.
 *
 * Works with Anope 2.0.x and 2.1.x (the same source builds on both).
 *
 * Problem: when InspIRCd restarts, every user is disconnected and Anope forgets
 * who was identified. They reconnect within seconds, but have to identify again,
 * which is a problem for people who are not at their computer.
 *
 * What this module does:
 *   1. Whenever a user is logged in to an account (IDENTIFY, SASL, certfp, ...)
 *      it records their nick, account and IP address.
 *   2. When the link to the IRCd is lost (or services shut down) that list is
 *      frozen as "pending", together with the time it was frozen.
 *   3. When services link again, if the downtime was no longer than
 *      "maxdowntime", a window opens (default 5 minutes). Anyone who connects
 *      with the SAME NICK from the SAME IP as a pending record is logged in to
 *      that account automatically, with a notice telling them so.
 *   4. When the window closes, all pending records are discarded and one summary line
 *      is written to the log: how many users were restored and how many were not (and why).
 *
 * Channel status: for every tracked user the module also remembers the channels
 * where they had op or voice (see statusmodes). When such a user is restored, the same modes
 * are given back as soon as they rejoin each of those channels (or straight away if they are
 * already in it), until the window closes. Anything ChanServ already gave them is left alone.
 *
 * Catching up: the module also makes sure everyone who is logged in right now is in its list,
 * not only people who log in after it starts. This runs when services link, when the module is loaded into a running
 * Anope, and about once a minute, so the first run on a network that is already up does not have to wait for people
 * to log in again. It only adds people who are identified, have a usable IP address and pass the usual eligibility
 * checks (not opers, excluded, opted out or exempt), and it logs how many it found.
 *
 * Reconnecting (off by default, see autoreconnect): while the link to the IRCd is down the module probes
 * the uplink address with a plain TCP connect, and logs when the IRCd is accepting connections again. Two things
 * help services come back by themselves:
 *   - Anope quits on an ERROR line from the uplink. With autoreconnect on, an ERROR that arrives on a fully synced
 *     link is swallowed so Anope stays running and uses its own reconnect (options:retrywait). An ERROR during the
 *     handshake (wrong password, missing module, ...) is left alone, so real configuration errors still stop Anope.
 *   - If the IRCd has been back for reconnectgrace seconds and services still have not relinked, services restart
 *     themselves in place (like OperServ RESTART). Turn that off with reconnectrestart = no.
 * A module cannot revive a services process that has already exited: for that use a systemd drop-in
 * (examples/anope-systemd-dropin.conf). Timers run when Anope's main loop wakes up (options:readtimeout, 5s by
 * default), so detection takes a few seconds.
 *
 * Guardrails:
 *   - single use: a pending record is consumed the first time it is matched
 *   - exact nick match and exact IP match (IPv6 is matched on a /64 by default)
 *   - an IP that had more than one identified account on it when the link dropped
 *     is skipped entirely (shared NAT, VPN exit, gateway...)
 *   - IRC opers (netadmins etc.) and services opers are NOT restored unless you
 *     turn on restoreopers / restoreservicesopers
 *   - accounts can opt out with /NS SET RESTORE OFF
 *   - listed accounts and listed address ranges are never restored
 *   - suspended and unconfirmed accounts are never restored
 *   - nothing is restored if services were down for longer than maxdowntime
 *   - the user is told what happened and every restore is logged
 *   - channel status is only given back to a user who was just restored, identified to the
 *     same account, in a channel they had that status in before the restart, and only
 *     while the window is open
 *
 * Configuration (modules.conf):
 *
 *   module
 *   {
 *       name = "ns_restore"
 *       window = 5m              # how long after (re)linking reconnects are accepted
 *       maxdowntime = 10m        # if the link was down longer than this, restore nothing (0 = never restore)
 *       ipv6prefix = 64          # IPv6 addresses are compared on this prefix length
 *       restoreopers = no        # yes = also restore people who were IRC opers (+o) when the link dropped
 *       restoreservicesopers = no  # yes = also restore accounts that are services opers
 *       strictsharedips = no     # yes = skip any IP that had more than one user connected (identified or not)
 *       restorestatus = yes      # yes = give restored users their channel status (see statusmodes) back when they rejoin
 *       statusmodes = "OP VOICE" # Anope channel status mode names to remember and restore (also HALFOP, PROTECT, OWNER)
 *       exclude = ""             # space separated accounts that are never restored
 *       exemptips = "127.0.0.0/8 ::1/128"  # addresses/ranges that are never restored
 *       database = "ns_restore.db"         # file in the services data directory (or an absolute path)
 *       autoreconnect = no       # yes = stay up when the IRCd goes away and bring services back once it is up again
 *       reconnectprobe = 5s      # how often to check whether the IRCd accepts connections again
 *       reconnectgrace = 20s     # after the IRCd is back, how long Anope gets to relink on its own before services restart
 *       reconnectrestart = yes   # no = never restart services, only log (Anope's own retry still applies)
 *       reconnectgiveup = 0      # stop and exit if the IRCd has not returned after this long (0 = keep waiting)
 *       reconnectmaxrestarts = 3 # at most this many in-place restarts per reconnectrestartperiod (0 = no limit)
 *       reconnectrestartperiod = 30m  # the period for reconnectmaxrestarts (1 minute to 24 hours)
 *       notify = ""              # space separated accounts told (by NickServ) when the module needs a rebuild
 *       rebuildflag = "ns_restore.needs-rebuild"  # flag file written by ns_restore-build.sh (data directory or absolute path)
 *   }
 *
 * Rebuild warning: ns_restore-build.sh writes the flag file when the module has to be rebuilt
 * for the installed Anope but that did not happen (build failed, or the hook did not run) and
 * deletes it after a good build. While the file exists, every online user identified to an
 * account in "notify" is sent its one-line reason by NickServ, once per flag, and anyone
 * listed who identifies later gets it then. It is always written to the log as well.
 *
 * and, in nickserv.conf, next to the other SET commands (optional, enables the opt-out):
 *
 *   command { service = "NickServ"; name = "SET RESTORE"; command = "nickserv/set/restore"; }
 *   command { service = "NickServ"; name = "SASET RESTORE"; command = "nickserv/saset/restore"; permission = "nickserv/saset/restore"; }
 */

#include "module.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <map>
#include <set>
#include <vector>
#include <utility>
#if __cplusplus >= 201103L
# include <type_traits>
#endif

/* ---- Anope 2.0 / 2.1 compatibility ---- */

#ifndef anope_override
# define anope_override override
#endif

#define NSR_OPTOUT_EXT "NS_NO_RESTORE"

#ifndef O_NOFOLLOW
# define O_NOFOLLOW 0
#endif
#ifndef O_NONBLOCK
# define O_NONBLOCK 0
#endif

namespace
{
	/* Anope's own mode names for status modes: "OP", "VOICE", "HALFOP", "PROTECT", "OWNER" */
	typedef std::vector<Anope::string> NSRModeNames;
	/* channel name (case-insensitive) -> the status modes the user had there */
	typedef Anope::map<NSRModeNames> NSRChanStatus;

	struct RestoreEntry
	{
		Anope::string nick;
		Anope::string account;
		Anope::string ipkey;
		time_t seen; /* last time we knew this person was online and identified */
		time_t regtime; /* when the nick was registered: stops a dropped and re-registered nick matching an old record */
		NSRChanStatus status; /* channels where they had op/voice (only filled in when restorestatus is on) */

		RestoreEntry() : seen(0), regtime(0) { }
	};

	/* A user's channel status is a string of mode characters in Anope 2.0 and a set of
	 * ChannelMode pointers in Anope 2.1. These overloads turn either into mode names. */
	void NSRAddStatusName(ChannelMode *cm, NSRModeNames &out)
	{
		if (cm && cm->type == MODE_STATUS)
			out.push_back(cm->name);
	}

	void NSRAddStatusName(char c, NSRModeNames &out)
	{
		NSRAddStatusName(ModeManager::FindChannelModeByChar(c), out);
	}

	template<typename C> void NSRStatusNames(const C &modes, NSRModeNames &out)
	{
		for (typename C::const_iterator it = modes.begin(); it != modes.end(); ++it)
			NSRAddStatusName(*it, out);
	}

	/* The registration time field is called time_registered in Anope 2.0 and (recent) 2.1 calls it registered. */
#if __cplusplus >= 201103L
	template<typename T> auto NSRRegTime(const T &na, int) -> decltype((void)na.registered, time_t())
	{
		return na.registered;
	}

	template<typename T> auto NSRRegTime(const T &na, long) -> decltype((void)na.time_registered, time_t())
	{
		return na.time_registered;
	}
#else
	template<typename T> time_t NSRRegTime(const T &na, int)
	{
		return na.time_registered;
	}
#endif
}

/* Address family Anope uses for an uplink: a bool called ipv6 in Anope 2.0 and (recent) 2.1 has an int called protocol. */
#if __cplusplus >= 201103L
template<typename T> auto NSRUplinkFamily(const T &u, int) -> decltype((void)u.protocol, int())
{
	return u.protocol;
}

template<typename T> auto NSRUplinkFamily(const T &u, long) -> decltype((void)u.ipv6, int())
{
	return u.ipv6 ? AF_INET6 : AF_INET;
}
#else
template<typename T> int NSRUplinkFamily(const T &u, int)
{
	return u.ipv6 ? AF_INET6 : AF_INET;
}
#endif

/* ---- NickServ SET RESTORE ON|OFF (per-user opt-out) ---- */

class CommandNSSetRestore : public Command
{
 public:
	CommandNSSetRestore(Module *creator, const Anope::string &sname = "nickserv/set/restore", size_t min = 1) : Command(creator, sname, min, min + 1)
	{
		this->SetDesc(_("Automatically identify you after a server restart"));
		this->SetSyntax("{ON | OFF}");
	}

	void Run(CommandSource &source, const Anope::string &user, const Anope::string &param)
	{
		if (Anope::ReadOnly)
		{
			source.Reply(READ_ONLY_MODE);
			return;
		}

		const NickAlias *na = NickAlias::Find(user);
		if (!na)
		{
			source.Reply(NICK_X_NOT_REGISTERED, user.c_str());
			return;
		}
		NickCore *nc = na->nc;

		if (param.equals_ci("ON"))
		{
			Log(nc == source.GetAccount() ? LOG_COMMAND : LOG_ADMIN, source, this) << "to enable restore after restart for " << nc->display;
			nc->Shrink<bool>(NSR_OPTOUT_EXT);
			source.Reply(_("Automatic identification after a server restart for %s is now \002on\002."), nc->display.c_str());
		}
		else if (param.equals_ci("OFF"))
		{
			Log(nc == source.GetAccount() ? LOG_COMMAND : LOG_ADMIN, source, this) << "to disable restore after restart for " << nc->display;
			nc->Extend<bool>(NSR_OPTOUT_EXT);
			source.Reply(_("Automatic identification after a server restart for %s is now \002off\002."), nc->display.c_str());
		}
		else
			this->OnSyntaxError(source, "");
	}

	void Execute(CommandSource &source, const std::vector<Anope::string> &params) anope_override
	{
		if (!source.nc)
			return;
		this->Run(source, source.nc->display, params[0]);
	}

	bool OnHelp(CommandSource &source, const Anope::string &) anope_override
	{
		this->SendSyntax(source);
		source.Reply(" ");
		source.Reply(_("When the network restarts, you are normally identified again automatically if you"));
		source.Reply(_("reconnect within a few minutes from the same address with the same nick."));
		source.Reply(_("Set this to OFF if you would rather always identify yourself manually."));
		return true;
	}
};

class CommandNSSASetRestore : public CommandNSSetRestore
{
 public:
	CommandNSSASetRestore(Module *creator) : CommandNSSetRestore(creator, "nickserv/saset/restore", 2)
	{
		this->ClearSyntax();
		this->SetSyntax(_("\037nickname\037 {ON | OFF}"));
	}

	void Execute(CommandSource &source, const std::vector<Anope::string> &params) anope_override
	{
		this->Run(source, params[0], params[1]);
	}

	bool OnHelp(CommandSource &source, const Anope::string &) anope_override
	{
		this->SendSyntax(source);
		source.Reply(" ");
		source.Reply(_("Enables or disables automatic identification after a server restart for the given nick."));
		return true;
	}
};

/* ---- timers ----
 *
 * The Timer API changed several times between Anope 2.0 and the 2.1 releases
 * (Tick(time_t), void Tick(), bool Tick()), so instead of guessing from the version
 * number we ask the compiler which one the installed Anope has. All our timers are
 * one-shot and re-arm themselves if they need to repeat.
 *
 * Anope 2.0.x builds modules as C++98 (-ansi), so the detection is only used when
 * the compiler is in C++11 mode or later (which is what 2.1.x uses). */

#if __cplusplus >= 201103L

struct NSRNoArgTick { };
template<typename T> auto NSRTickProbe(int) -> decltype(std::declval<T &>().Tick());
template<typename T> NSRNoArgTick NSRTickProbe(...);
typedef decltype(NSRTickProbe<Timer>(0)) NSRTickRet;

template<typename D> struct NSRDependent { typedef Timer type; };

template<typename R, typename D = void> class NSRTimerShim;

/* Anope 2.1.x (recent): bool Tick(), true = repeat */
template<typename D> class NSRTimerShim<bool, D> : public NSRDependent<D>::type
{
 public:
	NSRTimerShim(Module *m, time_t delay) : NSRDependent<D>::type(m, delay) { }
	virtual void Fire() = 0;
	bool Tick() anope_override { this->Fire(); return false; }
};

/* some 2.1.x releases: void Tick() */
template<typename D> class NSRTimerShim<void, D> : public NSRDependent<D>::type
{
 public:
	NSRTimerShim(Module *m, time_t delay) : NSRDependent<D>::type(m, delay) { }
	virtual void Fire() = 0;
	void Tick() anope_override { this->Fire(); }
};

/* early 2.1.x: void Tick(time_t) */
template<typename D> class NSRTimerShim<NSRNoArgTick, D> : public NSRDependent<D>::type
{
 public:
	NSRTimerShim(Module *m, time_t delay) : NSRDependent<D>::type(m, delay) { }
	virtual void Fire() = 0;
	void Tick(time_t) anope_override { this->Fire(); }
};

typedef NSRTimerShim<NSRTickRet> NSRTimer;

#else

/* Anope 2.0.x: void Tick(time_t) */
class NSRTimer : public Timer
{
 public:
	NSRTimer(Module *m, time_t delay) : Timer(m, delay) { }
	virtual void Fire() = 0;
	void Tick(time_t) anope_override { this->Fire(); }
};

#endif

class NSRestore;

class NSRestoreSaveTimer : public NSRTimer
{
	NSRestore *mod;

 public:
	NSRestoreSaveTimer(NSRestore *m, time_t interval);
	void Fire() anope_override;
};

/* Checks a restored user's channel status a few seconds after it was given back, and
 * gives it again if something (a timestamp reset by ChanServ, the IRCd) took it away. */
class NSRestoreStatusTimer : public NSRTimer
{
	NSRestore *mod;
	Anope::string uid, channel, account;
	NSRModeNames modes, already;

 public:
	NSRestoreStatusTimer(NSRestore *m, const Anope::string &u, const Anope::string &c, const Anope::string &a,
		const NSRModeNames &mm, const NSRModeNames &al);
	void Fire() anope_override;
};

/* Ticks once a second while the watchdog is waiting for the IRCd to come back. */
class NSRestoreWatchTimer : public NSRTimer
{
	NSRestore *mod;
	unsigned gen;

 public:
	NSRestoreWatchTimer(NSRestore *m, unsigned g);
	void Fire() anope_override;
};

class NSRestoreWindowTimer : public NSRTimer
{
	NSRestore *mod;
	unsigned gen;

 public:
	NSRestoreWindowTimer(NSRestore *m, time_t interval, unsigned g);
	void Fire() anope_override;
};

/* ---- the module ---- */

class NSRestore : public Module
{
	typedef std::map<Anope::string, RestoreEntry> LiveMap;
	typedef Anope::map<RestoreEntry> PendingMap;

	/* users who are identified right now, keyed by UID */
	LiveMap live;
	/* users who were identified when the link dropped, keyed by nick */
	PendingMap pending;

	bool window_open;
	time_t window_end;
	unsigned generation;

	bool loaded;
	bool dirty;
	time_t last_save;

	/* Status to give back: for each restored user (by UID) the channels still waiting for them. */
	struct StatusGrant
	{
		Anope::string account;
		NSRChanStatus status;
	};
	std::map<Anope::string, StatusGrant> grants;

	/* Numbers for the summary line that is logged when the window closes. */
	bool stats_active;
	unsigned stat_total; /* users who were identified when the link dropped */
	unsigned stat_skipped; /* of those, dropped before the window (shared IP, oper, opted out, ...) */
	unsigned stat_expired; /* dropped when services came back because they had been down too long */
	unsigned stat_restored;
	unsigned stat_refused; /* matched a record but were not restored (account gone, opted out, nick re-registered) */
	unsigned stat_status_stashed; /* status grants waiting for a user to rejoin */
	unsigned stat_status_applied;
	unsigned stat_status_already; /* grants that were not needed because the user already had the mode */
	std::map<Anope::string, unsigned> stat_modes;

	/* config */
	time_t window_len;
	time_t max_downtime;
	unsigned v6prefix;
	bool strict_shared_ips;
	bool restore_opers;
	bool restore_services_opers;
	bool restore_status;
	std::set<Anope::string> status_modes;
	Anope::string dbname;
	std::set<Anope::string> excluded;
	std::vector<cidr> exempts;

	/* reconnect watchdog (autoreconnect) */
	bool auto_reconnect;
	bool reconnect_restart;
	time_t probe_every;
	time_t restart_grace;
	time_t giveup_after;
	unsigned max_restarts; /* in-place restarts allowed per restart_period (0 = no limit) */
	time_t restart_period;
	bool watching;
	unsigned watch_gen;
	time_t watch_since; /* when the link was lost */
	time_t last_probe;
	time_t confirmed_at; /* when the IRCd was first seen accepting connections again (0 = not yet) */
	bool grace_logged;
	bool watch_lost; /* the link really was lost (not just the first connect at startup) */
	int probe_fd;
	time_t probe_begun;

	/* rebuild warning: accounts to tell, the flag file, and what we already told whom */
	std::set<Anope::string> notify_accounts;
	Anope::string flagname;
	bool flag_active;
	Anope::string flag_text;
	std::set<Anope::string> notified;

	/* per-account opt-out flag, stored with the account */
	SerializableExtensibleItem<bool> optout;
	CommandNSSetRestore commandnssetrestore;
	CommandNSSASetRestore commandnssasetrestore;

	/* ---- helpers ---- */

	BotInfo *NS() const
	{
		return Config->GetClient("NickServ");
	}

	Anope::string DbPath() const
	{
		if (!dbname.empty() && dbname[0] == '/')
			return dbname;
		return Anope::DataDir + "/" + dbname;
	}

	Anope::string FlagPath() const
	{
		if (!flagname.empty() && flagname[0] == '/')
			return flagname;
		return Anope::DataDir + "/" + flagname;
	}

	/* ---- identified users we may have missed ---- */

	/* Make sure everyone who is logged in right now is in our list. This covers the first run on a network that
	 * is already up (nobody has "just" logged in), users who were logged in before the module was loaded,
	 * and any login that did not reach us as an event. Also forgets entries for users who are gone. */
	unsigned SyncExisting(const char *why)
	{
		unsigned added = 0, skipped = 0, removed = 0;

		for (LiveMap::iterator it = live.begin(); it != live.end();)
		{
			User *u = User::Find(it->first);
			if (!u || u->Quitting() || !u->Account())
			{
				live.erase(it++);
				dirty = true;
				++removed;
			}
			else
				++it;
		}

		for (user_map::const_iterator it = UserListByNick.begin(); it != UserListByNick.end(); ++it)
		{
			User *u = it->second;
			if (!u || u->server == Me || u->Quitting() || !u->Account())
				continue;
			if (live.count(u->GetUID()))
				continue;

			const size_t before = live.size();
			Record(u);
			if (live.size() > before)
				++added;
			else
				++skipped;
		}

		if (added || removed)
		{
			Log(this) << why << ": " << added << " identified users were not being tracked and have been added"
				<< (skipped ? ", " + Num(skipped) + " not tracked (oper, excluded, opted out, exempt or unknown address)" : Anope::string())
				<< (removed ? ", " + Num(removed) + " stale entries removed" : Anope::string()) << ", now tracking " << live.size();
			if (added)
				Save(); /* so a crash right now does not lose them */
		}
		return added;
	}

	/* ---- reconnect watchdog ---- */

	/* The in-place restart replaces the whole process, so a counter in memory would start again at zero each time and
	 * a services process that can never sync would restart forever. The times of recent restarts are therefore kept in
	 * a small file next to the state file. It is only ever read as numbers and only ever holds a handful of lines. */
	Anope::string RestartsPath() const
	{
		return DbPath() + ".restarts";
	}

	std::vector<time_t> ReadRestarts() const
	{
		std::vector<time_t> out;
		int fd = ::open(RestartsPath().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0)
			return out;
		struct stat st;
		char buf[1024];
		ssize_t n = 0;
		if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
			n = ::read(fd, buf, sizeof(buf) - 1);
		::close(fd);
		if (n <= 0)
			return out;
		buf[n] = '\0';

		std::istringstream in(std::string(buf, static_cast<size_t>(n)));
		long long t;
		while (out.size() < 64 && (in >> t))
			if (t > 0 && t <= static_cast<long long>(Anope::CurTime) + 300 && static_cast<long long>(Anope::CurTime) - t < static_cast<long long>(restart_period))
				out.push_back(static_cast<time_t>(t));
		return out;
	}

	/* Is another in-place restart allowed right now? */
	bool RestartAllowed() const
	{
		return !max_restarts || ReadRestarts().size() < max_restarts;
	}

	void RecordRestart()
	{
		if (!max_restarts)
			return;
		std::vector<time_t> times = ReadRestarts();
		times.push_back(Anope::CurTime);

		std::ostringstream out;
		for (size_t i = 0; i < times.size(); ++i)
			out << static_cast<long long>(times[i]) << "\n";

		const Anope::string path = RestartsPath();
		const Anope::string tmp = path + ".tmp";
		::unlink(tmp.c_str());
		int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
		if (fd < 0)
		{
			Log(this) << "unable to write " << tmp << ": " << strerror(errno);
			return;
		}
		const std::string data = out.str();
		bool ok = ::write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size());
		::close(fd);
		if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0)
		{
			Log(this) << "unable to save " << path << ": " << strerror(errno);
			::unlink(tmp.c_str());
		}
	}

	bool Linked() const
	{
		Server *up = Servers::GetUplink();
		return UplinkSock && up && up->IsSynced();
	}

	void CloseProbe()
	{
		if (probe_fd >= 0)
		{
			::close(probe_fd);
			probe_fd = -1;
		}
	}

	enum ProbeResult { PROBE_FAILED, PROBE_PENDING, PROBE_OK };

	/* Is the IRCd accepting TCP connections on the uplink address? Non-blocking, one step per call. The probe
	 * connects and closes without sending anything. It never touches Anope's own uplink socket. */
	ProbeResult ProbeStep()
	{
		if (probe_fd < 0)
		{
			if (Config->Uplinks.empty())
				return PROBE_FAILED;
			size_t idx = static_cast<size_t>(Anope::CurrentUplink);
			if (idx >= Config->Uplinks.size())
				idx = 0;
			const Configuration::Uplink &up = Config->Uplinks[idx];

			std::ostringstream ps;
			ps << up.port;
			struct addrinfo hints, *res = NULL;
			memset(&hints, 0, sizeof(hints));
			hints.ai_family = NSRUplinkFamily(up, 0);
			hints.ai_socktype = SOCK_STREAM;
			if (::getaddrinfo(up.host.c_str(), ps.str().c_str(), &hints, &res) != 0 || !res)
				return PROBE_FAILED;

			int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
			if (fd < 0)
			{
				::freeaddrinfo(res);
				return PROBE_FAILED;
			}
			::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
			::fcntl(fd, F_SETFD, FD_CLOEXEC);
			const int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
			const int err = errno;
			::freeaddrinfo(res);

			if (rc == 0)
			{
				::close(fd);
				return PROBE_OK;
			}
			if (err != EINPROGRESS)
			{
				::close(fd);
				return PROBE_FAILED;
			}
			probe_fd = fd;
			probe_begun = Anope::CurTime;
			return PROBE_PENDING;
		}

		struct pollfd p;
		p.fd = probe_fd;
		p.events = POLLOUT;
		p.revents = 0;
		const int n = ::poll(&p, 1, 0);
		if (n == 0)
		{
			if (Anope::CurTime - probe_begun > 4)
			{
				CloseProbe();
				return PROBE_FAILED;
			}
			return PROBE_PENDING;
		}

		int soerr = 0;
		socklen_t len = sizeof(soerr);
		if (n < 0 || ::getsockopt(probe_fd, SOL_SOCKET, SO_ERROR, &soerr, &len) != 0)
			soerr = EIO;
		CloseProbe();
		return soerr == 0 ? PROBE_OK : PROBE_FAILED;
	}

	void StartWatch(const char *why, bool lost = false)
	{
		if (!auto_reconnect || Anope::Quitting)
			return;
		if (watching)
		{
			/* armed by a link attempt, and now the link is really gone */
			if (lost && !watch_lost)
			{
				watch_lost = true;
				watch_since = Anope::CurTime;
				confirmed_at = 0;
				Log(this) << "autoreconnect: watching for the IRCd (" << why << ")";
			}
			return;
		}
		watching = true;
		++watch_gen;
		watch_since = Anope::CurTime;
		last_probe = 0;
		confirmed_at = 0;
		grace_logged = false;
		watch_lost = lost;
		CloseProbe();
		if (lost)
			Log(this) << "autoreconnect: watching for the IRCd (" << why << ")";
		new NSRestoreWatchTimer(this, watch_gen);
	}

	void StopWatch()
	{
		watching = false;
		++watch_gen;
		CloseProbe();
	}

	/* The link is up again. */
	void WatchFinished()
	{
		if (!watching)
			return;
		if (watch_lost)
			Log(this) << "autoreconnect: services are linked to the IRCd again, " << (Anope::CurTime - watch_since) << " seconds after the link was lost";
		StopWatch();
	}

	static Anope::string Clean(const Anope::string &in)
	{
		std::string out;
		for (size_t i = 0; i < in.length() && out.size() < 200; ++i)
		{
			const unsigned char c = static_cast<unsigned char>(in[i]);
			if (c >= 0x20 && c < 0x7f)
				out += static_cast<char>(c);
		}
		return out.c_str();
	}

	/* ---- rebuild warning ---- */

	/* Read the first line of the flag file. The file is written by root, but it ends up in
	 * messages to people, so it is treated as untrusted: a regular file only, no symlinks, a
	 * small bounded read, printable ASCII only (no control codes, so no IRC line injection). */
	bool ReadFlag(Anope::string &out) const
	{
		if (flagname.empty())
			return false;

		int fd = ::open(FlagPath().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0)
			return false;

		struct stat st;
		if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
		{
			::close(fd);
			return false;
		}

		char buf[512];
		ssize_t n = ::read(fd, buf, sizeof(buf));
		::close(fd);
		if (n < 0)
			n = 0;

		std::string s;
		for (ssize_t i = 0; i < n; ++i)
		{
			unsigned char c = static_cast<unsigned char>(buf[i]);
			if (c == '\n' || c == '\r')
				break;
			if (c >= 0x20 && c < 0x7f)
				s += static_cast<char>(c);
		}
		if (s.size() > 300)
			s.resize(300);

		out = s.c_str();
		return true;
	}

	void SendFlag(User *u)
	{
		BotInfo *ns = NS();
		if (!ns || !u)
			return;
		u->SendMessage(ns, _("\002ns_restore needs attention:\002 %s"), flag_text.c_str());
		u->SendMessage(ns, _("To fix it, run \002ns_restore-build.sh\002 as root on the services server, then restart Anope."));
	}

	/* Tell one user, if they are identified to a listed account that has not been told yet. */
	void NotifyUser(User *u)
	{
		if (!flag_active || notify_accounts.empty() || !u || u->Quitting() || u->server == Me)
			return;
		NickCore *nc = u->Account();
		if (!nc)
			return;
		const Anope::string key = nc->display.lower();
		if (!notify_accounts.count(key) || notified.count(key))
			return;
		notified.insert(key);
		SendFlag(u);
	}

	/* Tell everyone who is online and identified to a listed account that has not been told yet.
	 * All sessions of one account get it together; later logins to that account do not. */
	void NotifyAll()
	{
		if (!flag_active || notify_accounts.empty())
			return;

		/* remember UIDs, not pointers */
		std::vector<Anope::string> uids;
		for (user_map::const_iterator it = UserListByNick.begin(); it != UserListByNick.end(); ++it)
			if (it->second->Account())
				uids.push_back(it->second->GetUID());

		std::set<Anope::string> sent;
		for (size_t i = 0; i < uids.size(); ++i)
		{
			User *u = User::Find(uids[i]);
			if (!u || u->Quitting() || u->server == Me)
				continue;
			NickCore *nc = u->Account();
			if (!nc)
				continue;
			const Anope::string key = nc->display.lower();
			if (!notify_accounts.count(key) || notified.count(key))
				continue;
			sent.insert(key);
			SendFlag(u);
		}
		notified.insert(sent.begin(), sent.end());
	}

	/* Look at the flag file: a new or changed one starts a new round of notices, a missing one ends it. */
	void CheckFlag()
	{
		Anope::string text;
		if (!ReadFlag(text))
		{
			if (flag_active)
				Log(this) << "rebuild warning cleared";
			flag_active = false;
			flag_text.clear();
			notified.clear();
			return;
		}

		if (text.empty())
			text = "the module may need to be rebuilt for the installed Anope";

		if (!flag_active || text != flag_text)
		{
			flag_active = true;
			flag_text = text;
			notified.clear();
			Log(this) << "REBUILD NEEDED: " << text;
			if (notify_accounts.empty())
				Log(this) << "no accounts are listed in notify, so nobody was messaged";
		}

		NotifyAll();
	}

	/* An IPv4 address that arrives in IPv4-mapped IPv6 form (::ffff:a.b.c.d). Anope does not turn these into plain IPv4,
	 * and masking one to a /64 would give every such user the same key (::/64). Returns the plain IPv4 text, or "". */
	static Anope::string MappedV4(const sockaddrs &ip)
	{
		if (!ip.valid() || !ip.ipv6())
			return "";
		const uint8_t *b = ip.sa6.sin6_addr.s6_addr;
		for (unsigned i = 0; i < 10; ++i)
			if (b[i])
				return "";
		if (b[10] != 0xFF || b[11] != 0xFF)
			return "";
		struct in_addr a;
		memcpy(&a, b + 12, sizeof(a));
		char buf[INET_ADDRSTRLEN];
		if (!::inet_ntop(AF_INET, &a, buf, sizeof(buf)))
			return "";
		return buf;
	}

	Anope::string IpKey(const sockaddrs &ip) const
	{
		if (!ip.valid())
			return "";
		const Anope::string v4 = MappedV4(ip);
		if (!v4.empty())
			return v4; /* same key as the plain IPv4 form of the same address */
		if (!ip.ipv6())
			return ip.addr();

		sockaddrs masked = ip;
		uint8_t *b = masked.sa6.sin6_addr.s6_addr;
		unsigned bits = v6prefix > 128 ? 128 : v6prefix;
		for (unsigned i = 0; i < 16; ++i)
		{
			if (bits >= 8)
				bits -= 8;
			else if (bits > 0)
			{
				b[i] &= static_cast<uint8_t>(0xFF << (8 - bits));
				bits = 0;
			}
			else
				b[i] = 0;
		}
		std::ostringstream ss;
		ss << masked.addr() << "/" << (v6prefix > 128 ? 128 : v6prefix);
		return ss.str();
	}

	bool IpExempt(const sockaddrs &ip)
	{
		for (size_t i = 0; i < exempts.size(); ++i)
			if (exempts[i].match(ip))
				return true;

		/* a mapped address is also checked as the plain IPv4 address it stands for, so 127.0.0.0/8 covers ::ffff:127.0.0.1 */
		const Anope::string v4 = MappedV4(ip);
		if (!v4.empty())
		{
			sockaddrs plain;
			plain.pton(AF_INET, v4);
			if (plain.valid())
				for (size_t i = 0; i < exempts.size(); ++i)
					if (exempts[i].match(plain))
						return true;
		}
		return false;
	}

	bool AccountEligible(const NickCore *nc) const
	{
		if (!nc)
			return false;
		if (!restore_services_opers && nc->IsServicesOper())
			return false;
		if (excluded.count(nc->display.lower()))
			return false;
		if (nc->HasExt(NSR_OPTOUT_EXT))
			return false;
		if (nc->HasExt("NS_SUSPENDED") || nc->HasExt("UNCONFIRMED"))
			return false;
		return true;
	}

	/* Is this currently-online record still fit to be kept? */
	bool LiveEligible(const Anope::string &uid, const RestoreEntry &e)
	{
		/* Several Anope paths log a user out without telling modules (a dropped or suspended nick, a deleted account),
		 * so check that the user is really still here and still logged in to the recorded account. */
		User *u = User::Find(uid);
		if (!u || u->Quitting())
			return false;
		NickCore *cur = u->Account();
		if (!cur || !cur->display.equals_ci(e.account))
			return false;
		if (!restore_opers && u->HasMode("OPER"))
			return false;
		return AccountEligible(NickCore::Find(e.account));
	}

	/* ---- channel status (op / voice) ---- */

	static Anope::string JoinNames(const NSRModeNames &v, const char *sep)
	{
		Anope::string out;
		for (size_t i = 0; i < v.size(); ++i)
		{
			if (i)
				out += sep;
			out += v[i];
		}
		return out;
	}

	/* The tracked status modes this user has right now, per channel. */
	NSRChanStatus CollectStatus(User *u) const
	{
		NSRChanStatus out;
		if (!restore_status || status_modes.empty() || !u)
			return out;

		for (User::ChanUserList::const_iterator it = u->chans.begin(); it != u->chans.end(); ++it)
		{
			if (!it->first || !it->second)
				continue;

			NSRModeNames all, keep;
			NSRStatusNames(it->second->status.Modes(), all);
			for (size_t i = 0; i < all.size(); ++i)
				if (status_modes.count(all[i]))
					keep.push_back(all[i]);
			if (!keep.empty())
				out[it->first->name] = keep;
		}
		return out;
	}

	/* Give u the listed status modes in c, skipping any that they already have. */
	void ApplyStatus(User *u, Channel *c, const NSRModeNames &modes, NSRModeNames *already = NULL)
	{
		if (!u || !c || !c->FindUser(u))
			return;

		NSRModeNames have;
		NSRStatusNames(c->FindUser(u)->status.Modes(), have);

		for (size_t i = 0; i < modes.size(); ++i)
		{
			if (!status_modes.count(modes[i]))
				continue;
			if (std::find(have.begin(), have.end(), modes[i]) != have.end())
			{
				++stat_status_already; /* ChanServ (or the IRCd) already gave it */
				if (already)
					already->push_back(modes[i]);
				Log(this) << u->nick << " already had " << modes[i] << " in " << c->name << ", checking again shortly";
				continue;
			}
			ChannelMode *cm = ModeManager::FindChannelModeByName(modes[i]);
			if (!cm || cm->type != MODE_STATUS)
				continue;
			c->SetMode(NULL, cm, u->GetUID(), false);
			++stat_status_applied;
			++stat_modes[modes[i]];
			Log(this) << "gave " << modes[i] << " back to " << u->nick << " in " << c->name;
		}
	}

	/* Called a few seconds after a grant: put back anything that has gone missing since. */
	void RecheckStatus(const Anope::string &uid, const Anope::string &chan, const Anope::string &account,
		const NSRModeNames &modes, const NSRModeNames &already)
	{
		User *u = User::Find(uid);
		Channel *c = Channel::Find(chan);
		if (!u || !c || !c->FindUser(u))
			return;
		NickCore *acct = u->Account();
		if (!acct || !acct->display.equals_ci(account))
			return;

		NSRModeNames have;
		NSRStatusNames(c->FindUser(u)->status.Modes(), have);
		for (size_t i = 0; i < modes.size(); ++i)
		{
			if (!status_modes.count(modes[i]) || std::find(have.begin(), have.end(), modes[i]) != have.end())
				continue;
			ChannelMode *cm = ModeManager::FindChannelModeByName(modes[i]);
			if (!cm || cm->type != MODE_STATUS)
				continue;
			c->SetMode(NULL, cm, u->GetUID(), false);
			Log(this) << "gave " << modes[i] << " back to " << u->nick << " in " << c->name << " again: it was removed after the first restore";
			if (stats_active && std::find(already.begin(), already.end(), modes[i]) != already.end())
			{
				/* we had counted this one as "already in place": it was not, in the end */
				if (stat_status_already)
					--stat_status_already;
				++stat_status_applied;
				++stat_modes[modes[i]];
			}
		}
	}

	/* A restored user rejoined (or was already in) a channel: give back what is waiting for them there. */
	void ApplyGrant(User *u, Channel *c)
	{
		if (!u || !c || grants.empty())
			return;

		std::map<Anope::string, StatusGrant>::iterator g = grants.find(u->GetUID());
		if (g == grants.end())
			return;

		/* only while they are still identified to the account that was restored */
		NickCore *acct = u->Account();
		if (!acct || !acct->display.equals_ci(g->second.account))
			return;

		NSRChanStatus::iterator s = g->second.status.find(c->name);
		if (s == g->second.status.end())
			return;

		const NSRModeNames modes = s->second;
		const Anope::string account = g->second.account;
		g->second.status.erase(s);
		if (g->second.status.empty())
			grants.erase(g);

		NSRModeNames already;
		ApplyStatus(u, c, modes, &already);
		new NSRestoreStatusTimer(this, u->GetUID(), c->name, account, modes, already);
	}

	/* Called once a user has been restored: remember which channels they should get status in,
	 * and handle the ones they are already in. */
	void StashStatus(User *u, NickCore *nc, const NSRChanStatus &wanted)
	{
		if (!restore_status || wanted.empty() || !u || !nc)
			return;

		StatusGrant g;
		g.account = nc->display;
		for (NSRChanStatus::const_iterator it = wanted.begin(); it != wanted.end(); ++it)
		{
			NSRModeNames keep;
			for (size_t i = 0; i < it->second.size(); ++i)
				if (status_modes.count(it->second[i]))
					keep.push_back(it->second[i]);
			if (keep.empty())
				continue;
			g.status[it->first] = keep;
			stat_status_stashed += static_cast<unsigned>(keep.size());
		}
		if (g.status.empty())
			return;

		const Anope::string uid = u->GetUID();
		grants[uid] = g;

		/* channels they are already in (users who were there when services linked) */
		std::vector<Anope::string> names;
		for (User::ChanUserList::const_iterator it = u->chans.begin(); it != u->chans.end(); ++it)
			if (it->first)
				names.push_back(it->first->name);
		for (size_t i = 0; i < names.size(); ++i)
		{
			User *cur = User::Find(uid);
			Channel *c = Channel::Find(names[i]);
			if (cur && c)
				ApplyGrant(cur, c);
		}
	}

	/* ---- the summary line ---- */

	void ResetStats(unsigned total, unsigned skipped)
	{
		stats_active = false;
		stat_total = total;
		stat_skipped = skipped;
		stat_expired = 0;
		stat_restored = 0;
		stat_refused = 0;
		stat_status_stashed = 0;
		stat_status_applied = 0;
		stat_status_already = 0;
		stat_modes.clear();
	}

	static Anope::string Num(unsigned n)
	{
		std::ostringstream ss;
		ss << n;
		return ss.str().c_str();
	}

	/* One line in the services log: how many people were and were not restored, and why not. */
	void LogSummary(const char *how)
	{
		if (!stat_total)
			return;

		/* Whatever is still pending was never claimed. Work out why, as far as we can tell. */
		unsigned noshow = 0, otherway = 0, wrongaddr = 0;
		for (PendingMap::const_iterator it = pending.begin(); it != pending.end(); ++it)
		{
			User *u = User::Find(it->second.nick, true);
			if (!u)
				++noshow;
			else
			{
				NickCore *a = u->Account();
				if (a && a->display.equals_ci(it->second.account))
					++otherway;
				else
					++wrongaddr;
			}
		}

		const unsigned restored = stat_restored > stat_total ? stat_total : stat_restored;
		const unsigned not_restored = stat_total - restored;

		std::vector<Anope::string> why;
		if (noshow)
			why.push_back(Num(noshow) + " did not reconnect");
		if (wrongaddr)
			why.push_back(Num(wrongaddr) + " reconnected from a different address");
		if (otherway)
			why.push_back(Num(otherway) + " identified another way");
		if (stat_refused)
			why.push_back(Num(stat_refused) + " refused (account changed or opted out)");
		if (stat_skipped)
			why.push_back(Num(stat_skipped) + " skipped (shared address, oper or excluded)");
		if (stat_expired)
			why.push_back(Num(stat_expired) + " expired (services were down too long)");

		Anope::string line = Anope::string("restore summary (") + how + "): " + Num(restored) + " of " + Num(stat_total)
			+ " users restored, " + Num(not_restored) + " not restored";
		if (!why.empty())
			line += " (" + JoinNames(why, ", ") + ")";

		if (restore_status && (stat_status_stashed || stat_status_applied || stat_status_already))
		{
			NSRModeNames per;
			for (std::map<Anope::string, unsigned>::const_iterator it = stat_modes.begin(); it != stat_modes.end(); ++it)
				per.push_back(it->first + " " + Num(it->second));

			line += "; channel status: " + Num(stat_status_applied) + " restored";
			if (!per.empty())
				line += " (" + JoinNames(per, ", ") + ")";
			if (stat_status_already)
				line += ", " + Num(stat_status_already) + " already in place";
			const unsigned used = stat_status_applied + stat_status_already;
			if (stat_status_stashed > used)
				line += ", " + Num(stat_status_stashed - used) + " not reapplied (user did not rejoin that channel in time)";
		}

		Log(this) << line;
	}

	/* ---- what would be restored ---- */

	/* Drop records whose IP address cannot be trusted to mean one person. */
	PendingMap Prune(const PendingMap &in, unsigned *dropped)
	{
		/* an IP that had several identified accounts on it */
		std::map<Anope::string, std::set<Anope::string> > accounts_by_ip;
		for (PendingMap::const_iterator it = in.begin(); it != in.end(); ++it)
			accounts_by_ip[it->second.ipkey].insert(it->second.account.lower());

		/* strict mode: an IP that has more than one user connected right now, identified or not */
		std::map<Anope::string, unsigned> users_by_ip;
		if (strict_shared_ips)
		{
			for (user_map::const_iterator it = UserListByNick.begin(); it != UserListByNick.end(); ++it)
			{
				User *u = it->second;
				if (u->server == Me || u->server->IsULined() || !u->ip.valid())
					continue;
				++users_by_ip[IpKey(u->ip)];
			}
		}

		PendingMap out;
		unsigned skipped = 0;
		for (PendingMap::const_iterator it = in.begin(); it != in.end(); ++it)
		{
			if (accounts_by_ip[it->second.ipkey].size() > 1)
			{
				++skipped;
				continue;
			}
			if (strict_shared_ips)
			{
				std::map<Anope::string, unsigned>::const_iterator f = users_by_ip.find(it->second.ipkey);
				if (f != users_by_ip.end() && f->second > 1)
				{
					++skipped;
					continue;
				}
			}
			out[it->first] = it->second;
		}

		if (dropped)
			*dropped = skipped;
		return out;
	}

	/* Everything that would be restored if the link dropped right now. */
	PendingMap Snapshot(unsigned *dropped)
	{
		PendingMap merged = pending;
		for (LiveMap::iterator it = live.begin(); it != live.end(); ++it)
		{
			if (!LiveEligible(it->first, it->second))
				continue;
			RestoreEntry e = it->second;
			e.seen = Anope::CurTime; /* confirmed online right now */
			e.status = CollectStatus(User::Find(it->first));

			/* status still waiting for this user to rejoin must survive a second link loss */
			std::map<Anope::string, StatusGrant>::const_iterator g = grants.find(it->first);
			if (g != grants.end())
				for (NSRChanStatus::const_iterator cs = g->second.status.begin(); cs != g->second.status.end(); ++cs)
				{
					NSRModeNames &have = e.status[cs->first];
					for (size_t i = 0; i < cs->second.size(); ++i)
						if (std::find(have.begin(), have.end(), cs->second[i]) == have.end())
							have.push_back(cs->second[i]);
				}

			merged[e.nick] = e;
		}
		return Prune(merged, dropped);
	}

	/* ---- persistence ---- */

	void Save()
	{
		PendingMap merged = Snapshot(NULL);

		std::ostringstream out;
		out << "ns_restore 3\n";
		for (PendingMap::const_iterator it = merged.begin(); it != merged.end(); ++it)
		{
			const RestoreEntry &e = it->second;
			out << "E " << e.nick << " " << e.account << " " << e.ipkey << " " << static_cast<long long>(e.seen)
				<< " " << static_cast<long long>(e.regtime) << "\n";
			for (NSRChanStatus::const_iterator cs = e.status.begin(); cs != e.status.end(); ++cs)
			{
				if (cs->first.empty() || cs->first.length() > 64 || cs->first.find_first_of(" \t,") != Anope::string::npos)
					continue;
				out << "S " << e.nick << " " << cs->first << " " << JoinNames(cs->second, ",") << "\n";
			}
		}

		const Anope::string path = DbPath();
		const Anope::string tmp = path + ".tmp";

		/* 0600: this file contains IP addresses. Never write through an existing file or symlink. */
		::unlink(tmp.c_str());
		int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
		if (fd < 0)
		{
			Log(this) << "unable to write " << tmp << ": " << strerror(errno);
			return;
		}

		const std::string data = out.str();
		size_t off = 0;
		bool ok = true;
		while (off < data.size())
		{
			ssize_t n = ::write(fd, data.data() + off, data.size() - off);
			if (n < 0)
			{
				ok = false;
				break;
			}
			off += static_cast<size_t>(n);
		}
		if (ok)
			ok = (::fsync(fd) == 0);
		::close(fd);

		if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0)
		{
			Log(this) << "unable to save " << path << ": " << strerror(errno);
			::unlink(tmp.c_str());
			return;
		}

		dirty = false;
		last_save = Anope::CurTime;
	}

	void Load()
	{
		std::ifstream in(DbPath().c_str());
		if (!in.is_open())
			return;

		/* The file is written by us, but never trust it blindly: bound everything we read from it. */
		std::string line;
		if (!std::getline(in, line) || (line != "ns_restore 1" && line != "ns_restore 2" && line != "ns_restore 3"))
			return;
		const bool v2 = (line != "ns_restore 1"); /* has the nick registration time */
		const bool v3 = (line == "ns_restore 3"); /* has channel status lines */

		PendingMap loaded_entries;
		unsigned lines = 0;
		while (lines++ < 200000 && std::getline(in, line))
		{
			if (line.size() > 512)
				continue;

			std::istringstream ls(line);
			std::string tag;
			if (!(ls >> tag))
				continue;

			if (tag == "S")
			{
				/* S <nick> <channel> <MODE,MODE>: status for the E line above it */
				std::string snick, schan, smodes;
				if (!v3 || !(ls >> snick >> schan >> smodes) || schan.size() > 64 || smodes.size() > 128)
					continue;
				bool printable = true;
				for (size_t i = 0; i < schan.size(); ++i)
					if (static_cast<unsigned char>(schan[i]) < 0x20 || static_cast<unsigned char>(schan[i]) == 0x7f)
						printable = false;
				PendingMap::iterator f = loaded_entries.find(snick);
				if (!printable || f == loaded_entries.end() || f->second.status.size() >= 100)
					continue;

				NSRModeNames names;
				std::istringstream ms(smodes);
				std::string m;
				while (names.size() < 8 && std::getline(ms, m, ','))
				{
					bool ok = !m.empty() && m.size() <= 32;
					for (size_t i = 0; ok && i < m.size(); ++i)
						ok = (m[i] >= 'A' && m[i] <= 'Z') || (m[i] >= '0' && m[i] <= '9') || m[i] == '_';
					if (ok)
						names.push_back(m);
				}
				if (!names.empty())
					f->second.status[schan] = names;
				continue;
			}

			std::string nick, account, ipkey;
			long long seen = 0, regtime = 0;
			if (tag != "E" || !(ls >> nick >> account >> ipkey >> seen))
				continue;
			if (v2 && !(ls >> regtime))
				continue;
			if (seen < 0 || static_cast<long long>(Anope::CurTime) + 300 < seen)
				continue; /* from the future: clock trouble or a damaged file */
			if (static_cast<long long>(Anope::CurTime) - seen > static_cast<long long>(max_downtime))
				continue;
			if (regtime < 0)
				regtime = 0;

			RestoreEntry e;
			e.nick = nick;
			e.account = account;
			e.ipkey = ipkey;
			e.seen = static_cast<time_t>(seen);
			e.regtime = static_cast<time_t>(regtime);
			loaded_entries[e.nick] = e;
		}

		const unsigned valid = static_cast<unsigned>(loaded_entries.size());
		pending = Prune(loaded_entries, NULL);
		ResetStats(valid, valid - static_cast<unsigned>(pending.size()));
		if (!pending.empty())
			Log(this) << "loaded " << pending.size() << " records from the last run";
	}

	/* ---- state changes ---- */

	/* Called when the link drops or services stop: everything we currently know
	 * about becomes "pending", minus anything we do not want to restore. */
	void Freeze()
	{
		window_open = false;
		++generation; /* invalidates any running window timer */

		/* the link dropped again before the window closed: report what happened so far */
		if (stats_active)
		{
			LogSummary("window cut short, the link was lost again");
			stats_active = false;
		}

		if (live.empty())
		{
			if (!pending.empty())
			{
				if (stat_total < pending.size())
					ResetStats(static_cast<unsigned>(pending.size()), 0);
				Save();
			}
			grants.clear();
			return;
		}

		const unsigned total = static_cast<unsigned>(live.size() + pending.size());
		unsigned dropped = 0;
		PendingMap frozen = Snapshot(&dropped);
		live.clear();
		grants.clear();
		pending = frozen;
		if (restore_status)
		{
			unsigned with_status = 0, entries = 0;
			for (PendingMap::const_iterator it = frozen.begin(); it != frozen.end(); ++it)
				if (!it->second.status.empty())
				{
					++with_status;
					entries += static_cast<unsigned>(it->second.status.size());
				}
			Log(this) << "recorded op/voice for " << with_status << " of " << frozen.size() << " users (" << entries << " channels)";
		}
		ResetStats(total, total - static_cast<unsigned>(frozen.size()));

		Log(this) << "frozen " << pending.size() << " records for restore";
		if (dropped)
			Log(this) << dropped << " records skipped because their IP address was shared";

		Save();
	}

	void OpenWindow()
	{
		unsigned too_old = 0;
		time_t oldest = 0;
		for (PendingMap::iterator it = pending.begin(); it != pending.end();)
		{
			time_t age = Anope::CurTime - it->second.seen;
			if (age > max_downtime)
			{
				if (age > oldest)
					oldest = age;
				++too_old;
				pending.erase(it++);
			}
			else
				++it;
		}

		stat_expired = too_old;
		if (too_old)
		{
			Log(this) << "services were down for about " << oldest << " seconds, longer than maxdowntime ("
				<< max_downtime << " seconds): " << too_old << " records discarded, nobody will be restored";
			dirty = true;
		}

		if (pending.empty())
		{
			window_open = false;
			if (too_old)
				LogSummary("no window opened, services were down too long");
			return;
		}

		stats_active = true;
		window_open = true;
		window_end = Anope::CurTime + window_len;
		++generation;
		new NSRestoreWindowTimer(this, window_len, generation);

		Log(this) << "linked, accepting " << pending.size() << " reconnects for " << window_len << " seconds";
	}

	/* ---- the actual restore ---- */

	bool TryRestore(User *u)
	{
		if (!window_open || Anope::CurTime > window_end)
			return false;
		if (!u || u->Quitting() || u->server == Me || u->server->IsULined() || u->Account())
			return false;
		if (!u->ip.valid() || IpExempt(u->ip))
			return false;

		PendingMap::iterator it = pending.find(u->nick);
		if (it == pending.end())
			return false;

		/* a mismatch does NOT burn the record, so the real owner can still reconnect */
		if (it->second.ipkey != IpKey(u->ip))
			return false;

		RestoreEntry e = it->second;
		NickCore *nc = NickCore::Find(e.account);
		NickAlias *na = NickAlias::Find(u->nick);

		/* from here on the record is spent whatever happens: single use */
		pending.erase(it);
		dirty = true;

		if (!nc || !na || na->nc != nc || !AccountEligible(nc))
		{
			++stat_refused;
			return false;
		}

		/* the nick was dropped and registered again since we recorded it: not the same owner */
		if (e.regtime && NSRRegTime(*na, 0) != e.regtime)
		{
			Log(this) << "not restoring " << u->GetDisplayedMask() << ": the nick was registered again since it was recorded";
			++stat_refused;
			return false;
		}

		u->Identify(na);

		BotInfo *ns = NS();
		if (ns)
			u->SendMessage(ns, _("You have been automatically identified as \002%s\002 because you reconnected "
			"from the same address shortly after a server restart. If this was not you, use "
			"\002/msg %s LOGOUT\002 and change your password. To turn this feature off for your account, "
				"use \002/msg %s SET RESTORE OFF\002."), nc->display.c_str(), ns->nick.c_str(), ns->nick.c_str());
		/* log the displayed (cloaked) mask only: real addresses must not end up in log channels */
		Log(this) << "automatically identified " << u->GetDisplayedMask() << " as " << nc->display << " after a link loss";
		++stat_restored;

		/* op/voice: given back as they rejoin their channels */
		StashStatus(u, nc, e.status);
		return true;
	}

	void Record(User *u)
	{
		if (!u || u->server == Me || u->Quitting())
			return;

		const Anope::string &uid = u->GetUID();
		NickCore *nc = u->Account();

		if (!nc || !AccountEligible(nc) || !u->ip.valid() || IpExempt(u->ip))
		{
			live.erase(uid);
			return;
		}

		RestoreEntry e;
		e.nick = u->nick;
		e.account = nc->display;
		e.ipkey = IpKey(u->ip);
		e.seen = Anope::CurTime;
		const NickAlias *na = NickAlias::Find(u->nick);
		e.regtime = na ? NSRRegTime(*na, 0) : 0;
		live[uid] = e;
		dirty = true;
	}

	static Configuration::Block *BlockPtr(Configuration::Block *b) { return b; }
	static Configuration::Block *BlockPtr(Configuration::Block &b) { return &b; }

	void Configure(Configuration::Block *block)
	{
		window_len = block->Get<time_t>("window", "5m");
		max_downtime = block->Get<time_t>("maxdowntime", "10m");
		v6prefix = block->Get<unsigned>("ipv6prefix", "64");
		strict_shared_ips = block->Get<bool>("strictsharedips", "no");
		restore_opers = block->Get<bool>("restoreopers", "no");
		restore_services_opers = block->Get<bool>("restoreservicesopers", "no");
		restore_status = block->Get<bool>("restorestatus", "yes");
		dbname = block->Get<const Anope::string>("database", "ns_restore.db");

		status_modes.clear();
		spacesepstream sm(block->Get<const Anope::string>("statusmodes", "OP VOICE"));
		for (Anope::string tok; sm.GetToken(tok);)
			status_modes.insert(tok.upper());

		/* sanity limits: a tiny prefix would make whole networks look like one address */
		if (v6prefix < 48 || v6prefix > 128)
		{
			Log(this) << "ipv6prefix must be between 48 and 128, using 64";
			v6prefix = 64;
		}
		if (window_len > 3600)
		{
			Log(this) << "window is limited to 1 hour";
			window_len = 3600;
		}

		excluded.clear();
		spacesepstream ex(block->Get<const Anope::string>("exclude", ""));
		for (Anope::string tok; ex.GetToken(tok);)
			excluded.insert(tok.lower());

		auto_reconnect = block->Get<bool>("autoreconnect", "no");
		reconnect_restart = block->Get<bool>("reconnectrestart", "yes");
		probe_every = block->Get<time_t>("reconnectprobe", "5s");
		restart_grace = block->Get<time_t>("reconnectgrace", "20s");
		giveup_after = block->Get<time_t>("reconnectgiveup", "0");
		max_restarts = block->Get<unsigned>("reconnectmaxrestarts", "3");
		restart_period = block->Get<time_t>("reconnectrestartperiod", "30m");
		if (max_restarts > 60)
			max_restarts = 60;
		if (restart_period < 60)
			restart_period = 60;
		if (restart_period > 86400)
			restart_period = 86400;
		if (probe_every < 1)
			probe_every = 1;
		if (probe_every > 300)
			probe_every = 300;
		if (restart_grace < 5)
			restart_grace = 5;
		if (giveup_after < 0)
			giveup_after = 0;
		if (!auto_reconnect)
			StopWatch();
		else if (!watching && !Linked())
			StartWatch("enabled while the IRCd link is down", true);

		flagname = block->Get<const Anope::string>("rebuildflag", "ns_restore.needs-rebuild");
		notify_accounts.clear();
		spacesepstream nt(block->Get<const Anope::string>("notify", ""));
		for (Anope::string tok; nt.GetToken(tok);)
			notify_accounts.insert(tok.lower());

		exempts.clear();
		spacesepstream ips(block->Get<const Anope::string>("exemptips", "127.0.0.0/8 ::1/128"));
		for (Anope::string tok; ips.GetToken(tok);)
		{
			cidr c(tok);
			if (c.valid())
				exempts.push_back(c);
			else
				Log(this) << "ignoring invalid exemptips entry " << tok;
		}

		if (!loaded)
		{
			loaded = true;

			Server *uplink = Servers::GetUplink();
			if (uplink && uplink->IsSynced())
			{
				/* Loaded or reloaded while services are already linked (OperServ MODLOAD / MODRELOAD).
				 * The saved file is out of date, so ignore it and learn who is identified right now. */
				SyncExisting("loaded while linked");
			}
			else
				Load();
		}

		CheckFlag();
	}

 public:
	NSRestore(const Anope::string &modname, const Anope::string &creator) : Module(modname, creator, THIRD)
		, window_open(false), window_end(0), generation(0), loaded(false), dirty(false), last_save(0)
		, stats_active(false), stat_total(0), stat_skipped(0), stat_expired(0), stat_restored(0), stat_refused(0)
		, stat_status_stashed(0), stat_status_applied(0), stat_status_already(0)
		, window_len(300), max_downtime(600), v6prefix(64), strict_shared_ips(false), restore_opers(false), restore_services_opers(false)
		, restore_status(true)
		, dbname("ns_restore.db")
		, auto_reconnect(false), reconnect_restart(true), probe_every(5), restart_grace(20), giveup_after(0), max_restarts(3), restart_period(1800)
		, watching(false), watch_gen(0), watch_since(0), last_probe(0), confirmed_at(0), grace_logged(false), watch_lost(false), probe_fd(-1), probe_begun(0)
		, flagname("ns_restore.needs-rebuild"), flag_active(false)
		, optout(this, NSR_OPTOUT_EXT)
		, commandnssetrestore(this), commandnssasetrestore(this)
	{
		this->SetAuthor("Flying Monkey");
		this->SetVersion("1.0");

		/* we must see connecting users before NickServ starts nagging them */
		ModuleManager::SetPriority(this, PRIORITY_FIRST);
		/* ...but for joins, go after ChanServ: it can lower a channel's timestamp and reset it, which wipes status */
		ModuleManager::SetPriority(this, I_OnJoinChannel, PRIORITY_LAST);

		new NSRestoreSaveTimer(this, 60);
	}

	~NSRestore()
	{
		CloseProbe();
	}

	/* called by the watch timer, once a second while waiting for the IRCd */
	void WatchTick(unsigned gen)
	{
		if (gen != watch_gen || !watching)
			return;
		if (Anope::Quitting)
		{
			StopWatch();
			return;
		}
		if (Linked())
		{
			WatchFinished();
			return;
		}

		const time_t down = Anope::CurTime - watch_since;
		if (giveup_after && down >= giveup_after)
		{
			Log(this) << "autoreconnect: the IRCd has not come back after " << down << " seconds (reconnectgiveup), services are shutting down";
			Anope::QuitReason = "ns_restore: the IRCd did not come back within reconnectgiveup";
			Anope::Quitting = true;
			StopWatch();
			return;
		}

		if (!confirmed_at)
		{
			if (probe_fd >= 0 || Anope::CurTime - last_probe >= probe_every)
			{
				if (probe_fd < 0)
					last_probe = Anope::CurTime;
				if (ProbeStep() == PROBE_OK)
				{
					confirmed_at = Anope::CurTime;
					Log(this) << "autoreconnect: the IRCd is accepting connections again after " << down << " seconds";
				}
			}
		}
		else
		{
			const time_t since = Anope::CurTime - confirmed_at;
			/* a link attempt that is still in progress gets extra time */
			const time_t allowed = restart_grace + (UplinkSock ? 60 : 0);
			if (since >= allowed)
			{
				if (reconnect_restart && RestartAllowed())
				{
					Log(this) << "autoreconnect: the IRCd has been back for " << since << " seconds and services have not relinked, restarting services";
					RecordRestart();
					Anope::QuitReason = "ns_restore: restarting to reconnect to the IRCd";
					Anope::Quitting = Anope::Restarting = true;
					StopWatch();
					return;
				}
				if (!grace_logged)
				{
					grace_logged = true;
					if (reconnect_restart)
						Log(this) << "autoreconnect: the IRCd has been back for " << since << " seconds and services have not relinked, but services have already restarted "
							<< max_restarts << " times in the last " << restart_period << " seconds (reconnectmaxrestarts), so they are not restarted again; leaving it to Anope's own retry (options:retrywait)";
					else
						Log(this) << "autoreconnect: the IRCd has been back for " << since << " seconds and services have not relinked, leaving it to Anope's own retry (options:retrywait)";
				}
			}
		}

		new NSRestoreWatchTimer(this, watch_gen);
	}

	/* called by the status re-check timer */
	void StatusTick(const Anope::string &uid, const Anope::string &chan, const Anope::string &account,
		const NSRModeNames &modes, const NSRModeNames &already)
	{
		RecheckStatus(uid, chan, account, modes, already);
	}

	/* called by the save timer */
	void SaveTick()
	{
		SyncExisting("periodic check");
		if (dirty || Anope::CurTime - last_save >= 60)
			Save();
		CheckFlag();
	}

	/* called by the window timer */
	void CloseWindow(unsigned gen)
	{
		if (gen != generation)
			return;

		window_open = false;
		if (stats_active)
		{
			LogSummary("window closed");
			stats_active = false;
		}
		else if (!pending.empty())
			Log(this) << "window closed, " << pending.size() << " records were not claimed";
		pending.clear();
		grants.clear();
		Save();
	}

	/* Anope 2.0 passes a pointer to the config and GetModule() returns a pointer;
	 * recent 2.1 passes references. Both overloads compile everywhere; the one that
	 * matches the installed Anope is the one that gets called. */
	void OnReload(Configuration::Conf *conf)
	{
		Configure(BlockPtr(conf->GetModule(this)));
	}

	void OnReload(Configuration::Conf &conf)
	{
		Configure(BlockPtr(conf.GetModule(this)));
	}

	/* ---- tracking who is identified ---- */

	void OnUserLogin(User *u) anope_override
	{
		Record(u);
		NotifyUser(u);
	}

	void OnNickIdentify(User *u) anope_override
	{
		Record(u);
		NotifyUser(u);
	}

	void OnNickLogout(User *u) anope_override
	{
		live.erase(u->GetUID());
		grants.erase(u->GetUID());
		dirty = true;
	}

	void OnUserQuit(User *u, const Anope::string &msg) anope_override
	{
		grants.erase(u->GetUID());
		if (live.erase(u->GetUID()))
			dirty = true;
	}

	/* a restored user joined a channel: give back the op/voice they had there.
	 * Anope calls this after ChanServ has set the modes it wants, so only what is still missing is added. */
	void OnJoinChannel(User *u, Channel *c) anope_override
	{
		ApplyGrant(u, c);
	}

	void OnUserNickChange(User *u, const Anope::string &oldnick) anope_override
	{
		LiveMap::iterator it = live.find(u->GetUID());
		if (it != live.end())
		{
			it->second.nick = u->nick;
			const NickAlias *na = NickAlias::Find(u->nick);
			it->second.regtime = na ? NSRRegTime(*na, 0) : 0;
			dirty = true;
		}
		else
			TryRestore(u);
	}

	/* ---- link state ---- */

	void OnServerDisconnect() anope_override
	{
		Freeze();
		StartWatch("link lost", true);
	}

	void OnShutdown() anope_override
	{
		StopWatch();
		Freeze();
	}

	void OnRestart() anope_override
	{
		StopWatch();
		Freeze();
	}

	void OnServerConnect() anope_override
	{
		OpenWindow();
		StartWatch("link attempt started"); /* if it fails before syncing there is no OnServerDisconnect */
	}

	/* Anope quits on an ERROR from the uplink. If autoreconnect is on and the link had fully synced, an ERROR means the
	 * IRCd is going away or dropping us, not a configuration problem, so swallow it and let Anope's own reconnect run.
	 * (The extra tags parameter is Anope 2.1; both signatures are declared so either version matches one of them.) */
	EventReturn HandleMessage(const Anope::string &command, const std::vector<Anope::string> &params)
	{
		if (!auto_reconnect || !command.equals_ci("ERROR"))
			return EVENT_CONTINUE;
		if (Anope::Quitting || !Linked())
			return EVENT_CONTINUE; /* during the handshake an ERROR means a real problem: quit as usual */

		Log(this) << "autoreconnect: the IRCd sent ERROR (" << Clean(params.empty() ? Anope::string() : params.back())
			<< "), staying up and waiting for it to come back";
		return EVENT_STOP;
	}

	EventReturn OnMessage(MessageSource &source, Anope::string &command, std::vector<Anope::string> &params)
	{
		return HandleMessage(command, params);
	}

	EventReturn OnMessage(MessageSource &source, Anope::string &command, std::vector<Anope::string> &params, Anope::map<Anope::string> &tags)
	{
		return HandleMessage(command, params);
	}

	/* users who were already connected when we linked (burst) */
	void OnServerSync(Server *s) anope_override
	{
		NotifyAll();

		if (s == Servers::GetUplink())
			WatchFinished();

		if (window_open)
			RestoreBurst(s);

		/* anyone logged in who we have not heard about (first run on a running network, missed logins) */
		SyncExisting("link synced");
	}

	void RestoreBurst(Server *s)
	{

		/* remember UIDs, not pointers: restoring someone runs other modules' code */
		std::vector<Anope::string> candidates;
		for (user_map::const_iterator it = UserListByNick.begin(); it != UserListByNick.end(); ++it)
			if (it->second->server == s)
				candidates.push_back(it->second->GetUID());

		for (size_t i = 0; i < candidates.size(); ++i)
		{
			User *u = User::Find(candidates[i]);
			if (u)
				TryRestore(u);
		}
	}

	/* users who connect while we are linked */
	void OnUserConnect(User *u, bool &exempt) anope_override
	{
		if (u->server && u->server->IsSynced())
			TryRestore(u);
	}

	/* show the setting in NickServ INFO for the owner */
	void OnNickInfo(CommandSource &source, NickAlias *na, InfoFormatter &info, bool show_hidden) anope_override
	{
		if (show_hidden)
			info[_("Restore after restart")] = na->nc->HasExt(NSR_OPTOUT_EXT) ? _("disabled") : _("enabled");
	}
};

NSRestoreSaveTimer::NSRestoreSaveTimer(NSRestore *m, time_t interval) : NSRTimer(m, interval), mod(m)
{
}

NSRestoreStatusTimer::NSRestoreStatusTimer(NSRestore *m, const Anope::string &u, const Anope::string &c, const Anope::string &a,
	const NSRModeNames &mm, const NSRModeNames &al) : NSRTimer(m, 3), mod(m), uid(u), channel(c), account(a), modes(mm), already(al)
{
}

void NSRestoreStatusTimer::Fire()
{
	mod->StatusTick(uid, channel, account, modes, already);
}

NSRestoreWatchTimer::NSRestoreWatchTimer(NSRestore *m, unsigned g) : NSRTimer(m, 1), mod(m), gen(g)
{
}

void NSRestoreWatchTimer::Fire()
{
	mod->WatchTick(gen);
}

NSRestoreWindowTimer::NSRestoreWindowTimer(NSRestore *m, time_t interval, unsigned g) : NSRTimer(m, interval), mod(m), gen(g)
{
}

void NSRestoreSaveTimer::Fire()
{
	mod->SaveTick();
	new NSRestoreSaveTimer(mod, 60); /* repeat */
}

void NSRestoreWindowTimer::Fire()
{
	mod->CloseWindow(gen);
}

MODULE_INIT(NSRestore)
