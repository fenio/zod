#include "zserver.h"
#include "packet_io.h"
#include "map_gen_core.h"
#include "zpath_debug.h"
#include "zprefs.h"

#include <time.h>
#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>		//close() for the LAN-IP probe socket
#include <sys/un.h>		//admin: AF_UNIX status socket the orchestrator queries
#include <fcntl.h>		//admin: O_NONBLOCK on that socket
#endif

using namespace COMMON;

// Best-effort LAN address other machines would use to reach this host. Opens a
// UDP socket "connected" to an off-machine address - no packets are actually
// sent; this just makes the kernel pick the outbound interface, which we read
// back with getsockname(). Returns "" if it can't be determined (e.g. no route).
static string GetLocalIP()
{
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	if(sock < 0) return "";

	struct sockaddr_in dest;
	memset(&dest, 0, sizeof(dest));
	dest.sin_family = AF_INET;
	dest.sin_port = htons(53);
	dest.sin_addr.s_addr = inet_addr("8.8.8.8");	//routed-to, never contacted

	string ip;
	if(connect(sock, (struct sockaddr*)&dest, sizeof(dest)) == 0)
	{
		struct sockaddr_in local;
		socklen_t len = sizeof(local);
		if(getsockname(sock, (struct sockaddr*)&local, &len) == 0)
		{
			const char *s = inet_ntoa(local.sin_addr);
			if(s) ip = s;
		}
	}

#ifdef _WIN32
	closesocket(sock);
#else
	close(sock);
#endif
	return ip;
}

// A writable path for the server's transient map files (random/generated maps
// are round-tripped through disk so their bytes can be sent to clients). The
// install data dir may be read-only, so use a temp dir. On Android /tmp and the
// TMP* env vars don't exist, but the cwd is the app's writable internal storage
// (set by AndroidExtractAssetsAndChdir), so write there.
static string ServerTempMapPath(const char *name)
{
#ifdef __ANDROID__
	return string("./") + name;
#else
	const char *tmp = getenv("TMPDIR");
	if(!tmp || !tmp[0]) tmp = getenv("TEMP");
	if(!tmp || !tmp[0]) tmp = getenv("TMP");
#ifdef _WIN32
	return (tmp && tmp[0]) ? string(tmp) + "\\" + name : string(name);
#else
	return (tmp && tmp[0]) ? string(tmp) + "/" + name : string("/tmp/") + name;
#endif
#endif
}

ZServer::ZServer() : ZCore()
{
	int i;

	//setup randomizer
	srand(time(0));
	
	current_map_i = -1;
	max_unlocked_i = 0;
	reload_same_map = false;
	next_ref_id = 0;
	game_on = false;
	auto_start_deadline = 0;   //matchmaking lobby countdown (none yet)
	allow_remote_clients = false;	//#158: loopback-only by default (no exposed port in singleplayer)
	menu_first = false;	//#79
	menu_mode_session = false;	//#136
	playing_generated_map = false;	//#136
	next_end_game_check_time = 0;
	next_stalemate_diag_time = 0;
	next_reset_game_time = 0;
	do_reset_game = false;
	end_return_to_menu = false;   //#244
	next_scuffle_time = 0;
	next_make_suggestions_time = 0;
	start_pause_at_ztime = -1;   //#181

	//bots
	for(int i=0;i<MAX_TEAM_TYPES;i++)
	{
		init_bot[i] = false;
		bot_thread[i] = NULL;
	}

	SetupEHandler();
	
	server_socket.SetEventHandler(&ehandler);
	server_socket.SetEventList(&ehandler.GetEventList());

	ZObject::SetDamageMissileList(&damage_missile_list);
}

ZServer::~ZServer()
{
	KillAllBots();
}

void ZServer::Setup()
{
	//randomizer
	SetupRandomizer();

	//registered?
	CheckRegistration();

	//load base settings
	if(settings_filename.length())
		zsettings.LoadSettings(settings_filename);
	else
	{
		//if we can't load the default filename, then make it
		if(!zsettings.LoadSettings("default_settings.txt"))
			zsettings.SaveSettings("default_settings.txt");
	}

	//load the map list
	if(map_list_name.size() && !ReadMapList())
			printf("ZServer::Setup:could not load map list '%s'\n", map_list_name.c_str());

	//init main server settings (if there are any)
	InitPerpetualServerSettings();

	//use selectable map list as map list?
	if(!map_name.size() && !map_list.size())
	{
		load_maps_randomly = false;
		map_list = selectable_map_list;

		printf("ZServer::Setup:using selectable map list as the map list\n");
	}

	//#77: in a sequential campaign the Change-Map menu IS the campaign - show those
	//maps in order (not the whole maps/ folder) so the per-map unlock and the gray
	//-out line up by index with max_unlocked_i.
	if(map_list.size() && !load_maps_randomly)
		selectable_map_list = map_list;


	//needed for pathfinding
	ZMap::ServerInit();

	//resume the single-player campaign where we left off
	LoadCampaignProgress();

	//#79: in menu-first mode, stay idle (game_on=false, no map) until the player
	//picks one from the menu. The map list is already read above, so the picker /
	//Play Campaign work; select_map / generate_map load the first map on demand.
	if(!menu_first)
		LoadNextMap();

	//start listen socket. #134: ZOD_PORT lets several instances run side by side
	//(e.g. a fleet of headless bot battles) without colliding on the default port.
	//#158: bind 127.0.0.1 only unless this is an explicit host (dedicated / -L), so a
	//normal singleplayer game opens no network-reachable port.
	int net_port = getenv("ZOD_PORT") ? atoi(getenv("ZOD_PORT")) : 2137;
	if(!server_socket.Start(net_port, !allow_remote_clients))
	{
		printf("ZServer::Setup:socket not setup\n");
		//#254: without this the only symptom is a menu with nothing in it - the
		//client connects to whatever is squatting on the port and hears silence
		ZDiag("SERVER: could not open listen port %d - a previous zod (or another program) "
			"is probably holding it; menus will stay empty. Kill the old process or "
			"relaunch with ZOD_PORT=<other port>.", net_port);
	}
	else if(allow_remote_clients)
	{
		//Hosting for remote players: tell the host the LAN address others must
		//point `zod -c <ip>` at. Useful no matter how host/join is eventually
		//surfaced (CLI flags today, an in-menu Multiplayer screen later).
		std::string ip = GetLocalIP();
		printf("ZServer::Setup:listening on 0.0.0.0 (all interfaces - hosting):%d\n", net_port);
		if(ip.empty())
			printf("ZServer::Setup:could not determine LAN IP; others join with  zod -c <your-ip>\n");
		else
			printf("ZServer::Setup:others on your LAN join with  zod -c %s\n", ip.c_str());
	}
	else
		printf("ZServer::Setup:listening on 127.0.0.1 (localhost only):%d\n", net_port);

	//init bots
	InitBots();
}

void ZServer::InitBot(int bot_team, bool do_init)
{
	if(bot_team<0) return;
	if(bot_team>=MAX_TEAM_TYPES) return;
	if(bot_team==NULL_TEAM) return;

	init_bot[bot_team] = do_init;
}

void ZServer::InitBots()
{
	for(int i=0;i<MAX_TEAM_TYPES;i++)
	{
		bot[i].SetDesiredTeam((team_type)i);
		bot[i].SetRemoteAddress("localhost");
		bot[i].SetBotBypassData(bot_bypass_data, bot_bypass_size);

		if(init_bot[i]) StartBot(i);
	}
}

int StartBotThreadFunc(void *vbot_ptr)
{
	ZBot *zbot_ptr = (ZBot *)vbot_ptr;

	//incase we set this previously to close it
	zbot_ptr->AllowRun();

	zbot_ptr->Setup();
	zbot_ptr->Run();

	return 0;
}

void ZServer::StartBot(int bot_team)
{
	if(bot_team<0) return;
	if(bot_team>=MAX_TEAM_TYPES) return;
	if(bot_team==NULL_TEAM) return;

	if(bot_thread[bot_team])
	{
		printf("ZServer::StartBot: bot already started: %s\n", team_type_string[bot_team].c_str());
		return;
	}

	bot_thread[bot_team] = SDL_CreateThread(StartBotThreadFunc, "bot", (void*)&bot[bot_team]);

	printf("ZServer::StartBot: bot started: %s\n", team_type_string[bot_team].c_str());
}

void ZServer::KillBot(int bot_team)
{
	if(bot_team<0) return;
	if(bot_team>=MAX_TEAM_TYPES) return;
	if(bot_team==NULL_TEAM) return;

	if(!bot_thread[bot_team]) return;

	bot[bot_team].AllowRun(false);

	int wait_status;
	SDL_WaitThread(bot_thread[bot_team], &wait_status);
	bot_thread[bot_team] = NULL;

	printf("ZServer::StartBot: bot stopped: %s\n", team_type_string[bot_team].c_str());
}

void ZServer::KillAllBots()
{
	for(int i=0;i<MAX_TEAM_TYPES;i++) if(bot_thread[i]) KillBot(i);
}

void ZServer::InitPerpetualServerSettings()
{
	if(p_settings_filename.length())
	{
		if(!psettings.LoadSettings(p_settings_filename))
			psettings.SaveSettings(p_settings_filename);
	}

	//#73: start at the game speed the player last chose. ztime keeps it across
	//maps within a session, and ChangeGameSpeed re-saves it whenever it changes.
	//#250(speed): but a HOSTED server (-d dedicated / -L) must start every match at
	//a neutral 100%. A dedicated server is reused across independent matches, and a
	//client changing the speed used to persist it (ZPrefs_Save) and get re-applied
	//here - so one 4x practice game silently made every later match 400% for
	//everyone. Singleplayer still restores the player's saved speed.
	if(allow_remote_clients)
		ztime.SetGameSpeed(1.0);
	else if(psettings.allow_game_speed_change)
		ztime.SetGameSpeed(zod_game_speed);

	//#134: ZOD_GAMESPEED overrides the sim speed for headless testing - lets a
	//bot-battle cover more game-time per wall-second when hunting timing bugs.
	if(getenv("ZOD_GAMESPEED")) ztime.SetGameSpeed(atof(getenv("ZOD_GAMESPEED")));

	ZDiag("server start: game speed %d%% (hosted=%d, saved=%d%%)",
		(int)(ztime.GameSpeed() * 100), (int)allow_remote_clients, (int)(zod_game_speed * 100));

	if(psettings.use_database && psettings.use_mysql)
	{
		string err_msg;

		if(zmysql.LoadDetails(err_msg, psettings))
		{
			if(zmysql.Connect(err_msg))
			{
				//make the initial users table if needed
				if(!zmysql.CreateUserTable(err_msg))
					printf("mysql error: %s\n", err_msg.c_str());

				if(!zmysql.CreateOnlineHistoryTable(err_msg))
					printf("mysql error: %s\n", err_msg.c_str());

				if(!zmysql.CreateAffiliateTable(err_msg))
					printf("mysql error: %s\n", err_msg.c_str());

				if(0)
				{
					ZMysqlUser new_user;
					bool added_user;

					new_user.username = "5";
					new_user.password = "5";
					new_user.loginname = "5";
					new_user.email = "5";
					new_user.voting_power = 5;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());

					new_user.username = "10";
					new_user.password = "10";
					new_user.loginname = "10";
					new_user.email = "10";
					new_user.voting_power = 10;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());

					new_user.username = "15";
					new_user.password = "15";
					new_user.loginname = "15";
					new_user.email = "15";
					new_user.voting_power = 15;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());

					new_user.username = "20";
					new_user.password = "20";
					new_user.loginname = "20";
					new_user.email = "20";
					new_user.voting_power = 20;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());

					new_user.username = "25";
					new_user.password = "25";
					new_user.loginname = "25";
					new_user.email = "25";
					new_user.voting_power = 25;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());

					new_user.username = "30";
					new_user.password = "30";
					new_user.loginname = "30";
					new_user.email = "30";
					new_user.voting_power = 30;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());

					new_user.username = "35";
					new_user.password = "35";
					new_user.loginname = "35";
					new_user.email = "35";
					new_user.voting_power = 35;

					if(!zmysql.AddUser(err_msg, new_user, added_user))
						printf("mysql error: %s\n", err_msg.c_str());
				}
			}
			else
				printf("mysql error: %s\n", err_msg.c_str());
		}
		else
			printf("mysql error: %s\n", err_msg.c_str());
	}

	InitOnlineHistory();
	InitSelectableMapList();
}

void ZServer::InitSelectableMapList()
{
	//if we can't read in the official list
	//and we can't make one
	//then just use the regular map list
	if(!ReadSelectableMapList() && !ReadSelectableMapListFromFolder())
		selectable_map_list = map_list;
}

void ZServer::ProcessEndGame()
{
	//needed for end animations
	RelayTeamsWonEnded();
	//for(int i=RED_TEAM;i<MAX_TEAM_TYPES;i++)
	//	if(team_units_available[i] >= 0)
	//		RelayTeamEnded(i, true);

	//update the dbs
	UpdateUsersWinLoses();

	game_on = false;

	// issue #47: in a campaign (sequential map list) a LOSS should retry the same
	// map, not advance. Work out which teams still have units, then whether any
	// HUMAN player (PLAYER_MODE, as opposed to a bot or spectator) survived. If
	// human players are in the game and all of them were wiped out, replay this
	// map instead of stepping to the next one. (No humans => normal rotation,
	// so bot-only/spectator games still advance.)
	{
		bool team_has_units[MAX_TEAM_TYPES];
		for(int i = 0; i < MAX_TEAM_TYPES; i++) team_has_units[i] = false;
		for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
		{
			unsigned char ot, oid;
			(*obj)->GetObjectID(ot, oid);
			if(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT)
				team_has_units[(*obj)->GetOwner()] = true;
		}

		bool any_human = false, human_survived = false;
		for(vector<p_info>::iterator p=player_info.begin(); p!=player_info.end(); p++)
			if(p->mode == PLAYER_MODE && p->team != NULL_TEAM && p->team < MAX_TEAM_TYPES)
			{
				any_human = true;
				if(team_has_units[p->team]) human_survived = true;
			}

		reload_same_map = !load_maps_randomly && any_human && !human_survived;
	}

	//set reset time?
	if(map_list.size())
	{
		do_reset_game = true;
		//#120: the client shows a post-match summary the player dismisses with a
		//click/Enter (which sends CONTINUE_AFTER_END and advances us immediately).
		//This is only a safety fallback so a disconnected/AFK client can't wedge
		//the game forever - generous, since the player is reading the summary.
		next_reset_game_time = current_time() + 120.0;
	}
	else
	{
		//#244: no map list (a dedicated single-map / multiplayer match, zod -d -m
		//<map>). There's nothing to advance to, so send clients back to their menu
		//once they dismiss the summary - otherwise they're stuck on it forever. Same
		//do_reset_game / CONTINUE_AFTER_END fast-path + 120s AFK fallback as above;
		//CheckResetGame() routes this to RETURN_TO_MENU instead of loading a map.
		do_reset_game = true;
		end_return_to_menu = true;
		next_reset_game_time = current_time() + 120.0;
	}

	//give clients the game over message
	BroadCastNews("The game has ended");

	//tell clients game over
	server_socket.SendMessageAll(END_GAME, NULL, 0);
}

//Generate a random skirmish map and start a game on it with the chosen
//number of bot enemies. Generation runs server-side so multiplayer clients
//get the map through the normal reset/relay path; the file is just a scratch
//handoff the server reads once.
void ZServer::GenerateAndStartMap(int enemies, int width, int height, int terrain, int tech, int vehicles)
{
	if(enemies < 1) enemies = 1;
	if(enemies > 3) enemies = 3;

	//writable scratch path (data dir may be read-only when installed)
	string out_path = ServerTempMapPath("zod_generated.map");

	unsigned int seed = (unsigned int)time(0) ^ (rand() << 1);

	if(!MapGen::Generate(out_path, enemies, width, height, terrain, tech, seed, vehicles))
	{
		printf("ZServer::GenerateAndStartMap: generation failed\n");
		BroadCastNews("map generation failed");
		return;
	}

	//load it and reset the game onto it (relays to all clients)
	DoResetGame(out_path);

	//#136: this is a generated/one-off map (LoadNextMap just cleared the flag) -
	//mark it so it returns to the menu when it ends instead of advancing a list.
	playing_generated_map = true;

	//#93: a generated map has no shareable file, but generation is deterministic
	//from these params + seed - so record the exact zod_mapgen command that
	//recreates it. Set AFTER DoResetGame (LoadNextMap just set it to the temp
	//path); the client requests the map - and gets this - asynchronously after.
	{
		char recipe[256];
		snprintf(recipe, sizeof(recipe),
			"generated: ./build/zod_mapgen -e %d -w %d -h %d -t %d -L %d -v %d -s %u -o repro.map",
			enemies, width, height, terrain, tech, vehicles, seed);
		game_repro_desc = recipe;
	}

	//start a bot on each enemy team (human is red / team 1)
	for(int t = RED_TEAM + 1; t <= RED_TEAM + enemies && t < MAX_TEAM_TYPES; t++)
		if(!bot_thread[t]) StartBot(t);

	BroadCastNews("new random map generated");
}

//#93: the error-path fallback (a map file failed to load, or none was set). Use
//the real generator (MapGen::Generate) so the fallback map is playable AND
//reproducible - a seeded recipe, like the menu's Generate Map. The old
//ZMap::MakeRandomMap (a structureless random-tile fill, unplayable and not
//seeded) is kept only as an absolute last resort if the real generator can't run
//(e.g. missing tileinfo assets). Runs inside LoadNextMap, which already cleared
//the game and expects zmap loaded on return.
void ZServer::LoadFallbackGeneratedMap()
{
	const int enemies = 1, width = 80, height = 100, terrain = 0, tech = 2, vehicles = 4;
	unsigned int seed = (unsigned int)time(0) ^ (rand() << 1);
	string out_path = ServerTempMapPath("zod_fallback.map");

	if(MapGen::Generate(out_path, enemies, width, height, terrain, tech, seed, vehicles))
	{
		zmap.ClearMap();
		if(zmap.Read(out_path.c_str()))
		{
			map_name = out_path;

			char recipe[256];
			snprintf(recipe, sizeof(recipe),
				"generated (fallback): ./build/zod_mapgen -e %d -w %d -h %d -t %d -L %d -v %d -s %u -o repro.map",
				enemies, width, height, terrain, tech, vehicles, seed);
			game_repro_desc = recipe;

			ZDiag("map fell back to a generated map (%s)", game_repro_desc.c_str());
			return;
		}
	}

	//real generator unavailable - last-ditch primitive fill so the game still has
	//a map to stand on (not playable, not reproducible - and flagged as such).
	zmap.MakeRandomMap();
	game_repro_desc = "(last-ditch random fill - generator unavailable, non-reproducible)";
	ZDiag("map generation fallback FAILED - used the primitive random fill");
}

void ZServer::DoResetGame(string map_name)
{
	//load next map
	LoadNextMap(map_name);

	//tell everyone the game has reset
	BroadCastNews("A new game has started");

	//tell them to reset
	server_socket.SendMessageAll(RESET_GAME, NULL, 0);
}

void ZServer::CheckResetGame()
{
	if(game_on) return;
	//#79: while idling on the menu, don't auto-load the first map - wait for the
	//player to pick one (which calls DoResetGame directly, bypassing this).
	if(menu_first) return;

	//#244: a dedicated single-map / multiplayer match just ended with no map list
	//to advance to. Once the summary is dismissed (CONTINUE_AFTER_END) or the AFK
	//fallback fires, drop clients back to their menu so they aren't stuck on the
	//summary forever. The now-idle match is reaped by the orchestrator's empty-exit.
	if(end_return_to_menu)
	{
		if(current_time() < next_reset_game_time) return;
		server_socket.SendMessageAll(RETURN_TO_MENU, NULL, 0);
		end_return_to_menu = false;
		do_reset_game = false;
		return;
	}

	if(!map_list.size()) return;
	if(current_time() < next_reset_game_time) return;

	//#136: after a generated/one-off map (in a menu-driven session) return to the
	//main menu instead of loading a map. Campaign maps still advance/replay as
	//before; direct-map / multiplayer launches are unaffected.
	if(menu_mode_session && playing_generated_map)
	{
		server_socket.SendMessageAll(RETURN_TO_MENU, NULL, 0);
		menu_first = true;
		return;
	}

	DoResetGame();
}

void ZServer::CheckEndGame()
{
	double &the_time = ztime.ztime;

	if(!game_on) return;

	if(the_time >= next_end_game_check_time)
	{
		next_end_game_check_time = the_time + 1.0;

		if(EndGameRequirementsMet())
			ProcessEndGame();
		else
			DiagStalemateCheck(the_time);
	}
}

//#54: the match ends only when <=1 team has any robot/vehicle/cannon. A team
//whose fort is gone but that still has a unit keeps the game running - and if
//that unit is stranded/unreachable (can't be killed), the game never ends. Log
//such fort-less-but-alive teams periodically so a report captures the stall
//instead of just "it stayed like this forever".
void ZServer::DiagStalemateCheck(double the_time)
{
	if(the_time < next_stalemate_diag_time) return;

	int team_units[MAX_TEAM_TYPES], team_forts[MAX_TEAM_TYPES];
	for(int t=0; t<MAX_TEAM_TYPES; t++) { team_units[t] = 0; team_forts[t] = 0; }

	for(vector<ZObject*>::iterator i=ols.object_list->begin(); i!=ols.object_list->end(); i++)
	{
		ZObject *o = *i;
		if(!o || o->IsDestroyed()) continue;

		int owner = o->GetOwner();
		if(owner < 1 || owner >= MAX_TEAM_TYPES) continue;

		unsigned char ot, oid;
		o->GetObjectID(ot, oid);

		if(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT) team_units[owner]++;
		else if(ot == BUILDING_OBJECT && (oid == FORT_FRONT || oid == FORT_BACK)) team_forts[owner]++;
	}

	bool any_fortless_alive = false;
	for(int t=1; t<MAX_TEAM_TYPES; t++)
		if(team_units[t] && !team_forts[t]) any_fortless_alive = true;

	if(!any_fortless_alive) return;   //ordinary ongoing game - nothing to flag

	next_stalemate_diag_time = the_time + 20.0;

	ZDiag("endgame-stall: match still running; fort-less team(s) kept alive by leftover units:");
	for(int t=1; t<MAX_TEAM_TYPES; t++)
		if(team_units[t] && !team_forts[t])
			ZDiag("   team %d: %d unit(s), no fort", t, team_units[t]);
}

bool ZServer::EndGameRequirementsMet()
{
	int i;
	bool team_available[MAX_TEAM_TYPES];
	int teams_available;

	//clear
	for(i=0;i<MAX_TEAM_TYPES;i++)
		team_available[i] = false;

	for(vector<ZObject*>::iterator obj=ols.passive_engagable_olist.begin(); obj!=ols.passive_engagable_olist.end(); obj++)
	{
		unsigned char ot, oid;
		
		(*obj)->GetObjectID(ot, oid);

		if(!(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT)) continue;

		team_available[(*obj)->GetOwner()] = true;
	}

	//how many teams exist?
	teams_available = 0;
	for(i=1;i<MAX_TEAM_TYPES;i++)
		teams_available += team_available[i];

	return (teams_available <= 1);
}

void ZServer::ResetGame()
{
	//clear stuff out
	zmap.ClearMap();

	//no missiles... no!
	damage_missile_list.clear();

	//clear out the object lists
	ols.DeleteAllObjects();

	////clear object list
	//for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
	//	delete *obj;

	//object_list.clear();

	////clear specific object lists
	//flag_object_list.clear();
}

void ZServer::LoadNextMap(string override_map_name)
{
	//#79: a map is loading, so we're no longer idling on the menu - from here on
	//campaign auto-advance (CheckResetGame) works normally.
	menu_first = false;
	//#136: assume a campaign/list map; GenerateAndStartMap re-sets this true after
	//its reset so only generated/one-off maps return to the menu when they end.
	playing_generated_map = false;

	//#75: apply the chosen max-units-per-team for this game (read fresh each game,
	//so an Options change takes effect from the next game, not the running one).
	max_units_per_team = zod_max_units_per_team;

	//clear stuff
	ResetGame();

	//load map list
	if(override_map_name.size())
	{
		map_name = override_map_name;

		//#154: keep the campaign index in sync with the map actually loaded.
		//Selecting a campaign level from the menu loads it by name (override),
		//but used to leave current_map_i pointing at the resumed position. So
		//after a win NextInMapList() advanced from the STALE index - e.g. you
		//win level 3, it steps off the old index and never reaches level 4, so
		//level 4 stays locked no matter how many times you win. Re-point the
		//index at the loaded map. A generated/one-off map isn't in map_list, so
		//no match leaves the index alone.
		if(!load_maps_randomly)
			for(int i=0;i<(int)map_list.size();i++)
				if(map_list[i] == override_map_name) { current_map_i = i; break; }
	}
	else if(map_list.size())
	{
		// issue #47: on a campaign loss, replay this map instead of advancing
		if(reload_same_map && current_map_i >= 0 && current_map_i < (int)map_list.size())
			BroadCastNews("You lost - retrying this map");
		else
			NextInMapList();

		map_name = map_list[current_map_i];
	}

	reload_same_map = false;

	//#93: default repro descriptor = the map file. GenerateAndStartMap overrides
	//this with the zod_mapgen recipe after it resets onto a generated map.
	game_repro_desc = map_name;

	//load map
	if(map_name.size())
	{
		if(!zmap.Read(map_name.c_str()))
		{
			printf("ZServer::LoadNextMap:could not load map '%s'; falling back to a generated map\n", map_name.c_str());
			ZDiag("map load FAILED: '%s' - using a generated map", map_name.c_str());
			LoadFallbackGeneratedMap();
		}
		else
		{
			ZDiag("game started on map: %s", map_name.c_str());
			ZDiag("active auto-grab radius: vehicle=%d flag=%d (px)",
				zsettings.auto_grab_vehicle_distance, zsettings.auto_grab_flag_distance);
		}
	}
	else
	{
		printf("ZServer::LoadNextMap:no map set to load; generating a map\n");
		LoadFallbackGeneratedMap();
	}

			
	InitObjects();
	InitZones();

	//#134: ZOD_AUTOSTART skips the start-screen pause - lets a headless bot-vs-bot
	//battle (no human to click "start") run on its own, e.g. to hunt teleport bugs.
	start_pause_at_ztime = -1;
	if(psettings.start_map_paused && !getenv("ZOD_AUTOSTART"))
	{
		//#181: units spawn stacked on their spawn point and only walk into their
		//standard formation once the world runs. In a local singleplayer game let
		//it run for a moment before the start-screen pause goes up, so the player
		//meets formed-up squads. Hosted/MP servers keep the immediate pause: the
		//lobby flow and the orchestrator's "started = un-paused" probe (#239) both
		//read the pause state, and a briefly-running match would corrupt both.
		if(!allow_remote_clients)
		{
			//if the previous game sat paused (e.g. a map picked from the menu while
			//paused), unfreeze first - a frozen ztime would never reach the deadline,
			//leaving a live timer to re-pause the player 3s into their game instead
			ResumeGame();
			start_pause_at_ztime = ztime.ztime + 3.0;
		}
		else
			PauseGame();
	}

	game_on = true;

	//dev: ZOD_PFBENCH=N runs the deterministic A* benchmark on this map and exits.
	if(getenv("ZOD_PFBENCH"))
	{
		int n = atoi(getenv("ZOD_PFBENCH"));
		if(n <= 0) n = 200;
		zmap.GetPathFinder().RunBenchmark(n);
		exit(0);
	}
}

//#181: raise the start-screen pause armed by LoadNextMap once the settle window
//has passed. If someone paused by hand inside the window, that pause stands - we
//never stack a second one on top.
void ZServer::CheckDelayedStartPause()
{
	if(start_pause_at_ztime < 0) return;
	if(ztime.ztime < start_pause_at_ztime) return;

	start_pause_at_ztime = -1;

	if(game_on && !ztime.IsPaused())
	{
		ZDiag("start pause raised after the spawn-settle window (#181)");
		PauseGame();
	}
}

int ZServer::NextInMapList()
{
	if(!map_list.size())
	{
		printf("NextInMapList::error, no maps in the map list\n");
		return -1;
	}

	if(load_maps_randomly)
	{
		current_map_i = rand() % map_list.size();
	}
	else
	{
		current_map_i++;
		if(current_map_i >= map_list.size()) current_map_i = 0;
	}

	if(current_map_i != -1)
		printf("NextInMapList::returning %d '%s'\n", current_map_i, map_list[current_map_i].c_str());

	//#77: reaching a map unlocks it. NextInMapList only advances on a win or the
	//initial/resumed load (a loss replays via reload_same_map without coming here),
	//so the watermark only ever climbs. Don't let the end-of-list wrap to 0 lower it.
	if(!load_maps_randomly && current_map_i > max_unlocked_i)
		max_unlocked_i = current_map_i;

	//remember how far the campaign has progressed
	SaveCampaignProgress();

	return current_map_i;
}

string ZServer::CampaignProgressPath()
{
	const char *home = getenv("HOME");
	if(!home || !*home) home = getenv("USERPROFILE"); //Windows
	//No home dir (e.g. Android, where HOME is unset and the cwd is the app's
	//writable internal storage) - fall back to the cwd, matching prefs_path() in
	//zprefs.cpp so campaign progress persists like the other settings do. #178.
	if(!home || !*home) return ".zod_campaign_progress";
	return string(home) + "/.zod_campaign_progress";
}

void ZServer::SaveCampaignProgress()
{
	//only meaningful for a sequential (non-random) map-list campaign
	if(load_maps_randomly) return;
	if(!map_list.size()) return;

	string path = CampaignProgressPath();
	if(!path.size()) return;

	FILE *fp = fopen(path.c_str(), "w");
	if(!fp) return;
	//line 1: where you are; line 2: highest map unlocked (#77)
	fprintf(fp, "%d\n%d\n", current_map_i, max_unlocked_i);
	fclose(fp);
}

void ZServer::LoadCampaignProgress()
{
	if(load_maps_randomly) return;
	if(!map_list.size()) return;

	string path = CampaignProgressPath();
	if(!path.size()) return;

	FILE *fp = fopen(path.c_str(), "r");
	if(!fp) return;

	int idx = -1, unlocked = -1;
	int got = fscanf(fp, "%d %d", &idx, &unlocked);
	if(got >= 1 && idx >= 0 && idx < (int)map_list.size())
	{
		//resume AT idx: set current_map_i so the first NextInMapList() lands on it
		current_map_i = idx - 1;
		printf("ZServer: resuming campaign at map %d ('%s')\n", idx, map_list[idx].c_str());
	}
	//#77: second line is the unlock watermark. Old single-line files (got==1) have
	//none - fall back to the resume index so existing saves stay consistent.
	if(got >= 2 && unlocked >= 0)
		max_unlocked_i = unlocked;
	else if(got >= 1 && idx >= 0)
		max_unlocked_i = idx;
	if(max_unlocked_i >= (int)map_list.size()) max_unlocked_i = (int)map_list.size() - 1;
	fclose(fp);
}

bool ZServer::ReadMapList()
{
	FILE *fp;
	char cur_line[500];
	bool loaded = false;

	map_list.clear();

	fp = fopen(map_list_name.c_str(), "r");

	if(!fp) 
	{
		printf("ReadMapList::could not load '%s'\n", map_list_name.c_str());
		return false;
	}

	//random?
	if(fgets(cur_line , 500 , fp))
	{
		clean_newline(cur_line, 500);
		load_maps_randomly = atoi(cur_line);
	}

	//all the maps
	while(fgets(cur_line , 500 , fp))
	{
		clean_newline(cur_line, 500);
		if(strlen(cur_line))
		{
			map_list.push_back(cur_line);
			loaded = true;
		}
	}

	fclose(fp);

	return loaded;
}

bool ZServer::ReadSelectableMapList()
{
	FILE *fp;
	char cur_line[500];
	bool loaded = false;

	//is there even a file set?
	if(!psettings.selectable_map_list.length()) return false;

	selectable_map_list.clear();

	fp = fopen(psettings.selectable_map_list.c_str(), "r");

	if(!fp) 
	{
		printf("ReadSelectableMapList::could not load '%s'\n", psettings.selectable_map_list.c_str());
		return false;
	}

	//load the maps
	while(fgets(cur_line , 500 , fp))
	{
		clean_newline(cur_line, 500);
		if(strlen(cur_line))
		{
			selectable_map_list.push_back(cur_line);
			loaded = true;
		}
	}

	fclose(fp);

	return loaded;
}

bool ZServer::ReadSelectableMapListFromFolder(string foldername)
{
	vector<string> mlist;

	//read list (default "maps" - where the .map files actually live; the
	//old default of "." scanned the working dir and always came up empty,
	//so the Select Map dialog was blank unless a map list file was set)
	mlist = directory_filelist(foldername);

	//find only .maps
	parse_filelist(mlist, ".map");

	//sort list
	sort(mlist.begin(), mlist.end(), sort_string_func);

	//directory_filelist returns bare names; entries must be loadable paths
	//(they go straight to zmap.Read), so prefix the folder back on
	if(foldername.size())
	{
		string prefix = foldername;
		if(prefix[prefix.size()-1] != '/') prefix += '/';

		for(vector<string>::iterator i=mlist.begin(); i!=mlist.end(); ++i)
			*i = prefix + *i;
	}

	if(mlist.size())
	{
		selectable_map_list = mlist;
		return true;
	}
	else
	{
		printf("ReadSelectableMapListFromFolder::no *.map files found in '%s'\n", foldername.c_str());
		return false;
	}
}

void ZServer::InitZones()
{
	//this function sets all the buildings / zones to their correct initial owners
	//and links them all accordingly
	for(vector<ZObject*>::iterator i=object_list.begin(); i!=object_list.end(); i++)
	{
		map_zone_info *the_zone;
		unsigned char iot;
		unsigned char ioid;
		int x, y;

		(*i)->GetObjectID(iot, ioid);
		(*i)->GetCords(x, y);

		//is this a fort, then just set the zone to the forts owner
		if(iot == BUILDING_OBJECT && (ioid == FORT_FRONT || ioid == FORT_BACK))
		{
			the_zone = zmap.GetZone(x,y);

			if(the_zone) 
			{
				the_zone->owner = (*i)->GetOwner();

				//init any other buildings in this zone
				for(vector<ZObject*>::iterator j=object_list.begin(); j!=object_list.end(); j++)
				{
					unsigned char ot, oid;
					int ox, oy;

					(*j)->GetObjectID(ot, oid);
					(*j)->GetCords(ox, oy);

					if(ot == BUILDING_OBJECT)
						if(the_zone == zmap.GetZone(ox,oy))
							(*j)->SetOwner((*i)->GetOwner());
				}
			}
		}

		//is this a flag, then let it know its zone
		else if(iot == MAP_ITEM_OBJECT && ioid == FLAG_ITEM)
		{
			the_zone = zmap.GetZone(x,y);

			if(the_zone) 
				((OFlag*)(*i))->SetZone(the_zone, zmap, object_list);
		}
	}

	//now that all the buildings have their correct initial teams, set default productions
	for(vector<ZObject*>::iterator i=object_list.begin(); i!=object_list.end(); i++)
		(*i)->SetBuildingDefaultProduction();

	//do this...
	ResetZoneOwnagePercentages();
}

//moved to zserverolists
//void ZServer::SetupFlagList()
//{
//	flag_object_list.clear();
//
//	for(vector<ZObject*>::iterator i=object_list.begin(); i!=object_list.end(); i++)
//	{
//		unsigned char ot, oid;
//		(*i)->GetObjectID(ot, oid);
//
//		if(ot == MAP_ITEM_OBJECT && oid == FLAG_ITEM)
//			flag_object_list.push_back(*i);
//	}
//}

ZObject *ZServer::CreateRobotGroup(unsigned char oid, int x, int y, int owner, vector<ZObject*> *obj_list, int robot_amount, int health_percent)
{
	//int robot_amount;
	int i;
	ZObject *leader_obj;
	ZObject *minion_obj;

	//simple check
	if(oid >= MAX_ROBOT_TYPES) return NULL;

	if(robot_amount == 0)
		return NULL;

	if(robot_amount < 0) robot_amount = zsettings.GetUnitSettings(ROBOT_OBJECT, oid).group_amount;

	//create leader
	leader_obj = CreateObject(ROBOT_OBJECT, oid, x, y, owner, obj_list, 0, 0, health_percent);
	robot_amount--;

	if(!leader_obj) return NULL;

	//create minions
	for(i=0;i<robot_amount;i++)
	{
		minion_obj = CreateObject(ROBOT_OBJECT, oid, x, y, owner, obj_list, 0, 0, health_percent);
		
		if(minion_obj)
		{
			leader_obj->AddGroupMinion(minion_obj);
			minion_obj->SetGroupLeader(leader_obj);
		}
	}

	return leader_obj;
}

ZObject *ZServer::CreateObject(unsigned char ot, unsigned char oid, int x, int y, int owner, vector<ZObject*> *obj_list, int blevel, unsigned short extra_links, int health_percent)
{
   	ZObject *new_object_ptr = NULL;

	//if(ot == MAP_ITEM_OBJECT && oid != FLAG_ITEM) return NULL;

	//checks
	if(!CreateObjectOk(ot, oid, x, y, owner, blevel, extra_links)) return NULL;
   	
   	switch(ot)
   	{
   		case BUILDING_OBJECT:
   			switch(oid)
   			{
   				case FORT_FRONT:
   					new_object_ptr = new BFort(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type, true);
   					break;
   				case FORT_BACK:
   					new_object_ptr = new BFort(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type, false);
   					break;
   				case RADAR:
   					new_object_ptr = new BRadar(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type);
   					break;
   				case REPAIR:
   					new_object_ptr = new BRepair(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type);
   					break;
   				case ROBOT_FACTORY:
   					new_object_ptr = new BRobot(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type);
   					break;
   				case VEHICLE_FACTORY:
   					new_object_ptr = new BVehicle(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type);
   					break;
				case BRIDGE_VERT:
					new_object_ptr = new BBridge(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type, true, extra_links);
					break;
				case BRIDGE_HORZ:
					new_object_ptr = new BBridge(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type, false, extra_links);
					break;
   			}
   			break;
   		case CANNON_OBJECT:
   			switch(oid)
   			{
   				case GATLING:
   					new_object_ptr = new CGatling(&ztime, &zsettings, false);
   					break;
   				case GUN:
   					new_object_ptr = new CGun(&ztime, &zsettings, false);
   					break;
   				case HOWITZER:
   					new_object_ptr = new CHowitzer(&ztime, &zsettings, false);
   					break;
   				case MISSILE_CANNON:
   					new_object_ptr = new CMissileCannon(&ztime, &zsettings, false);
   					break;
   			}
   			break;
   		case VEHICLE_OBJECT:
   			switch(oid)
   			{
   				case JEEP:
   					new_object_ptr = new VJeep(&ztime, &zsettings);
   					break;
   				case LIGHT:
   					new_object_ptr = new VLight(&ztime, &zsettings);
   					break;
   				case MEDIUM:
   					new_object_ptr = new VMedium(&ztime, &zsettings);
   					break;
   				case HEAVY:
   					new_object_ptr = new VHeavy(&ztime, &zsettings);
   					break;
   				case APC:
   					new_object_ptr = new VAPC(&ztime, &zsettings);
   					break;
   				case MISSILE_LAUNCHER:
   					new_object_ptr = new VMissileLauncher(&ztime, &zsettings);
   					break;
   				case CRANE:
   					new_object_ptr = new VCrane(&ztime, &zsettings);
   					break;
   			}
   			
   			//for fun
   			if(new_object_ptr)
   				new_object_ptr->SetDirection(rand()%MAX_ANGLE_TYPES);
   			break;
   		case ROBOT_OBJECT:
   			switch(oid)
   			{
   				case GRUNT:
   					new_object_ptr = new RGrunt(&ztime, &zsettings);
   					break;
   				case PSYCHO:
   					new_object_ptr = new RPsycho(&ztime, &zsettings);
   					break;
   				case SNIPER:
   					new_object_ptr = new RSniper(&ztime, &zsettings);
   					break;
   				case TOUGH:
   					new_object_ptr = new RTough(&ztime, &zsettings);
   					break;
   				case PYRO:
   					new_object_ptr = new RPyro(&ztime, &zsettings);
   					break;
   				case LASER:
   					new_object_ptr = new RLaser(&ztime, &zsettings);
   					break;
   			}
   			break;
   		case MAP_ITEM_OBJECT:
   			switch(oid)
   			{
   				case FLAG_ITEM:
   					new_object_ptr = new OFlag(&ztime, &zsettings);
   					break;
				case ROCK_ITEM:
   					new_object_ptr = new ORock(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type);
   					break;
				case GRENADES_ITEM:
					new_object_ptr = new OGrenades(&ztime, &zsettings);
					break;
				case ROCKETS_ITEM:
					new_object_ptr = new ORockets(&ztime, &zsettings);
					break;
				case HUT_ITEM:
					new_object_ptr = new OHut(&ztime, &zsettings, (planet_type)zmap.GetMapBasics().terrain_type);
					break;
   			}

			if(oid >= MAP0_ITEM && oid <= MAP21_ITEM)
				new_object_ptr = new OMapObject(&ztime, &zsettings, oid);

   			break;
   	}
   	
   	if(new_object_ptr) 
   	{
		new_object_ptr->SetMap(&zmap);
   		new_object_ptr->SetOwner((team_type)owner);
   		new_object_ptr->SetCords(x,y);
		new_object_ptr->SetRefID(next_ref_id++);
		new_object_ptr->SetBuildList(&buildlist);
		new_object_ptr->SetConnectedZone(zmap);
		new_object_ptr->SetUnitLimitReachedList(unit_limit_reached);
		new_object_ptr->SetLevel(blevel);
		new_object_ptr->SetMapImpassables(zmap);
		new_object_ptr->SetInitialDrivers();
		new_object_ptr->SetHealthPercent(health_percent, zmap);
		new_object_ptr->InitRealMoveSpeed(zmap);
   
		if(obj_list)
   			obj_list->push_back(new_object_ptr);
		else
			ols.AddObject(new_object_ptr);
   		
//   		printf("object added to game:%s of %s\n", new_object_ptr->GetObjectName().c_str(), team_type_string[i->owner].c_str());
   	}

	//should work here
	ProcessChangeObjectAmount();

	return new_object_ptr;
}

void ZServer::InitObjects()
{
	for(vector<map_object>::iterator i=zmap.GetObjectList().begin(); i!=zmap.GetObjectList().end(); i++)
	{
		if(!CheckMapObject(*i)) continue;

		if(i->object_type == ROBOT_OBJECT)
			CreateRobotGroup(i->object_id, i->x*16, i->y*16, i->owner, NULL, -1, i->health_percent);
		else
			CreateObject(i->object_type, i->object_id, i->x*16, i->y*16, i->owner, NULL, i->blevel, i->extra_links, i->health_percent);
	}

	//if we have a new object_list then we need a new flag list
	//ols.SetupFlagList();

	//make sure you can not eject fort turret cannons
	MakeAllFortTurretsUnEjectable();

	//#183: offer cranes only on maps that have bridges (server-authoritative
	//production validation). Runs per map load, so it refreshes on map changes.
	buildlist.SetMapHasBridges(MapHasBridges());

	////as with all creation / deletions
	//ProcessChangeObjectAmount();
}

bool ZServer::CheckMapObject(map_object &m_obj)
{
	//some checks
	if(m_obj.object_type < 0 || m_obj.object_type >= MAX_MAP_OBJECT_TYPES)
	{
		printf("ZServer::CheckMapObject:bad type\n");
		return false;
	}

	if(m_obj.object_id < 0)
	{
		printf("ZServer::CheckMapObject:unused id\n");
		return false;
	}

	switch(m_obj.object_type)
	{
	case BUILDING_OBJECT:
		if(m_obj.object_id >= MAX_BUILDING_TYPES)
		{
			printf("ZServer::CheckMapObject:bad id\n");
			return false;
		}
		break;
	case CANNON_OBJECT:
		if(m_obj.object_id >= MAX_CANNON_TYPES)
		{
			printf("ZServer::CheckMapObject:bad id\n");
			return false;
		}
		break;
	case VEHICLE_OBJECT:
		if(m_obj.object_id >= MAX_VEHICLE_TYPES)
		{
			printf("ZServer::CheckMapObject:bad id\n");
			return false;
		}
		break;
	case ROBOT_OBJECT:
		if(m_obj.object_id >= MAX_ROBOT_TYPES)
		{
			printf("ZServer::CheckMapObject:bad id\n");
			return false;
		}
		break;
	case MAP_ITEM_OBJECT:
		if(m_obj.object_id >= MAX_ITEM_TYPES)
		{
			printf("ZServer::CheckMapObject:bad id\n");
			return false;
		}
		break;
	default:
		printf("ZServer::CheckMapObject:unused id\n");
		break;
	}

	if(m_obj.owner < 0 || m_obj.owner >= MAX_TEAM_TYPES)
	{
		printf("ZServer::CheckMapObject:bad team\n");
		return false;
	}

	if(m_obj.x < 0 || m_obj.y < 0)
	{
		printf("ZServer::CheckMapObject:bad coordinate\n");
		return false;
	}

	if(m_obj.object_type == BUILDING_OBJECT && (m_obj.blevel < 0 || m_obj.blevel >= MAX_BUILDING_LEVELS))
	{
		printf("ZServer::CheckMapObject:bad blevel\n");
		return false;
	}

	return true;
}

void ZServer::Run()
{
	double whole_time;
	double process_objects_time;

	while(allow_run)
	{
		whole_time = current_time();

		ztime.UpdateTime();
// 		printf("zserver\n");
		
		//check for tcp events
		server_socket.Process();
		
		//process events
		ehandler.ProcessEvents();

		//suggest something?
		CheckPlayerSuggestions();

		//vote expired?
		CheckVoteExpired();

		//scuffle
		ScuffleUnits();

		//run stuff
		process_objects_time = current_time();
		ProcessObjects();
		process_objects_time = current_time() - process_objects_time;

		//process missiles
		ProcessMissiles();

		//orchestrator status file + empty-match self-exit (both opt-in via env)
		CheckStatusAndIdle();

		//matchmaking lobby: advance the all-ready countdown (-> fill with bots + start).
		//Cheap no-op once the game is running (returns immediately when not paused).
		CheckAutoStart();

		//#181: put up the start pause once freshly spawned squads have settled
		CheckDelayedStartPause();

		//check for endgame
		CheckEndGame();
		CheckResetGame();

		//insert history
		CheckUpdateOnlineHistory();

		whole_time = current_time() - whole_time;
		//printf("server:: whole_time:%lf \t process_objects:%lf\n", whole_time, process_objects_time);
		
		//pause
		uni_pause(10);
	}
}

#ifndef _WIN32
//Open the LOCAL admin/status socket (AF_UNIX) the orchestrator queries on
//demand. Returns the listening fd, or -1 if it couldn't be set up.
static int OpenAdminSocket(const char *path)
{
	unlink(path); //clear any stale socket left by a previous run

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if(fd < 0) return -1;

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

	//::bind to get the socket call, not std::bind (using namespace std is in scope)
	if(::bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
	if(listen(fd, 4) < 0) { close(fd); return -1; }
	fcntl(fd, F_SETFL, O_NONBLOCK); //non-blocking accept so the game loop never stalls

	return fd;
}
#endif

//Orchestrator status signal. Two opt-in features, both driven by env vars the
//orchestrator sets when it spawns this server, and both LOCAL ONLY - never
//reachable over the network, so the players connecting to this match can't see
//them. Cost nothing unless the env vars are set.
//  ZOD_STATUS_SOCK     - an AF_UNIX socket the orchestrator connects to ON DEMAND
//                        to pull {"players":N,"map":...}. A query, not a periodic
//                        push - no data file to poll, go stale, or corrupt.
//  ZOD_EMPTY_EXIT_SECS - self-exit once empty this long, so the orchestrator reaps us.
void ZServer::CheckStatusAndIdle()
{
	static bool inited = false;
	static double empty_exit_secs = 0;
#ifndef _WIN32
	static int admin_fd = -1;
#endif

	if(!inited)
	{
		inited = true;
		empty_exit_secs = getenv("ZOD_EMPTY_EXIT_SECS") ? atof(getenv("ZOD_EMPTY_EXIT_SECS")) : 0;
#ifndef _WIN32
		const char *sock = getenv("ZOD_STATUS_SOCK");
		if(sock && sock[0])
		{
			admin_fd = OpenAdminSocket(sock);
			if(admin_fd < 0)
				printf("ZServer: could not open admin socket '%s'\n", sock);
		}
#endif
	}

	bool have_admin = false;
#ifndef _WIN32
	have_admin = (admin_fd >= 0);
#endif
	if(!have_admin && empty_exit_secs <= 0) return; //neither feature opted in

	//count actual human players (PLAYER_MODE). Bots connect as clients too but
	//carry BOT_MODE, so they're excluded - otherwise an all-bot match would never
	//read empty and the reported count would be inflated.
	int players = 0;
	for(size_t i = 0; i < player_info.size(); i++)
		if(player_info[i].mode == PLAYER_MODE) players++;

#ifndef _WIN32
	//(a) answer one pending admin query (non-blocking, so the loop never stalls).
	//The orchestrator connects, reads the snapshot, disconnects.
	if(admin_fd >= 0)
	{
		int c = accept(admin_fd, NULL, NULL);
		if(c >= 0)
		{
			char buf[160];
			//"started" = the match has un-paused (game running, no longer a joinable
			//lobby), so the orchestrator can stop offering it for matchmaking.
			int n = snprintf(buf, sizeof(buf), "{\"players\":%d,\"started\":%d,\"map\":\"%s\"}\n",
				players, ztime.IsPaused() ? 0 : 1, map_name.c_str());
			if(n > 0) write(c, buf, (size_t)n);
			close(c);
		}
	}
#endif

	//(b) self-exit once the match has sat empty long enough, so the orchestrator
	//reaps it. The clock starts at boot, so a match nobody ever joins is cleaned
	//up too.
	if(empty_exit_secs > 0)
	{
		static double empty_since = -1;
		double now = current_time();

		if(players > 0)
			empty_since = -1;
		else
		{
			if(empty_since < 0) empty_since = now;
			if(now - empty_since >= empty_exit_secs)
			{
				printf("ZServer: empty for %.0fs - exiting for orchestrator reap\n",
					now - empty_since);
				allow_run = false;
			}
		}
	}
}

void ZServer::ScuffleUnits()
{
	double &the_time = ztime.ztime;

	if(the_time >= next_scuffle_time)
	{
		vector<ZObject*>::iterator i, j;

		next_scuffle_time = the_time + 1.0;

		for(i=ols.mobile_olist.begin(); i!=ols.mobile_olist.end(); i++)
		{
			int x, y;
			int w, h;
			unsigned char ot, oid;

			(*i)->GetObjectID(ot, oid);

			if(!(ot == VEHICLE_OBJECT || ot == ROBOT_OBJECT)) continue;
			if((*i)->GetOwner() == NULL_TEAM) continue;
			if((*i)->GetWayPointList().size()) continue;

			(*i)->GetCenterCords(x, y);
			(*i)->GetDimensionsPixel(w, h);

			//ok does it overlap any other moveable units?
			for(j=ols.mobile_olist.begin(); j!=ols.mobile_olist.end(); j++)
				if(*j != *i && (*i)->GetOwner() == (*j)->GetOwner())
			{
				int jx, jy;
				int jw, jh;
				int shift, offset;
				unsigned char jot, joid;

				(*j)->GetObjectID(jot, joid);

				if(!(jot == VEHICLE_OBJECT || jot == ROBOT_OBJECT)) continue;
				if((*j)->GetOwner() == NULL_TEAM) continue;
				if((*j)->GetWayPointList().size()) continue;

				(*j)->GetCenterCords(jx, jy);
				(*j)->GetDimensionsPixel(jw, jh);

				//are their centers roughly within 2 pixels away?
				if(abs(x - jx) >= 6) continue;
				if(abs(y - jy) >= 6) continue;

				//scuffle..
				waypoint init_movepoint;
				
				init_movepoint.mode = MOVE_WP;
				init_movepoint.ref_id = -1;

				shift = rand() % ((jw >> 1) + (w >> 1));
				if(rand() % 2) init_movepoint.x = x - shift;
				else init_movepoint.x = x + shift;

				shift = rand() % ((jh >> 1) + (h >> 1));
				if(rand() % 2) init_movepoint.y = y - shift;
				else init_movepoint.y = y + shift;

				(*i)->GetWayPointList().push_back(init_movepoint);

				break;
			}
		}
	}
}

void ZServer::ProcessMissiles()
{
	double &the_time = ztime.ztime;

	for(vector<damage_missile>::iterator i=damage_missile_list.begin(); i!=damage_missile_list.end();)
	{
		if(the_time >= i->explode_time)
		{
			ProcessMissileDamage(*i);
			i = damage_missile_list.erase(i);
		}
		else
			i++;
	}

	//the objects push new objects into this queue, so we need to move it to the real one
	//also do CheckUnitLimitReached if required
	for(vector<damage_missile>::iterator i=new_damage_missile_list.begin(); i!=new_damage_missile_list.end(); i++)
		damage_missile_list.push_back(*i);
	new_damage_missile_list.clear();
}

void ZServer::ProcessMissileDamage(damage_missile &the_missile)
{
	double &the_time = ztime.ztime;
	int &x = the_missile.x;
	int &y = the_missile.y;
	int &radius = the_missile.radius;
	int &team = the_missile.team;
	int &damage = the_missile.damage;
	vector<ZObject*>::iterator obj;

	for(obj=object_list.begin(); obj!=object_list.end(); obj++)
		if(!(*obj)->IsDestroyed() && (team == NULL_TEAM || (*obj)->GetOwner() != team))
		{
			int tx, ty;
			int dx, dy;
			float mag;

			//#260: shots at a building are aimed at its near side (#208), which can be
			//further from its centre than the blast radius - so measure from the aim point
			unsigned char ot, oid;
			(*obj)->GetObjectID(ot, oid);
			if(the_missile.target_ref_id == (*obj)->GetRefID() && ot == BUILDING_OBJECT)
			{
				tx = the_missile.aim_x;
				ty = the_missile.aim_y;
			}
			else
				(*obj)->GetCenterCords(tx, ty);

			dx = x - tx;
			dy = y - ty;

			//quick check
			if(abs(dx) > radius) continue;
			if(abs(dy) > radius) continue;
			
			mag = sqrt((float)((dx * dx) + (dy * dy)));

			//slow check
			if(mag >= radius) continue;

			//printf("missile hit %s dist:%lf\n", (*obj)->GetObjectName().c_str(), mag);

			(*obj)->DamageHealth(damage * (1.0 - (mag / radius)), zmap);

			(*obj)->SetDamagedByMissileTime(the_time);

			if(the_missile.attacker_ref_id != -1 && 
				the_missile.attack_player_given && 
				the_missile.target_ref_id == (*obj)->GetRefID() &&
				(*obj)->IsDestroyed())
			{
				RelayPortraitAnim(the_missile.attacker_ref_id, TARGET_DESTROYED_ANIM);
			}

			UpdateObjectHealth(*obj, the_missile.attacker_ref_id);
		}
}

void ZServer::ProcessPathFindingResults()
{
	zmap.GetPathFinder().Lock_List();

	vector<ZPath_Finding_Response*>::iterator pf;
	for(pf=zmap.GetPathFinder().GetList().begin(); pf!=zmap.GetPathFinder().GetList().end(); pf++)
	{
		ZObject *obj;

		obj = GetObjectFromID((*pf)->obj_ref_id, object_list);
		if(obj) obj->PostPathFindingResult(*pf);
	}

	zmap.GetPathFinder().Clear_Response_List();

	zmap.GetPathFinder().Unlock_List();
}

void ZServer::ProcessObjects()
{
	char *data;
	int size;
	double &the_time = ztime.ztime;
	vector<ZObject*>::iterator obj;
	double path_time;
	double delete_time;
	double process_time;
	double update_time;
	double whole_time;

	whole_time = current_time();

	delete_time = current_time();
	//kill all those that need to die
	for(obj=object_list.begin(); obj!=object_list.end();)
	{
		if((*obj)->KillMe(the_time))
			obj = DeleteObject(obj);
		else
			obj++;
	}
	delete_time = current_time() - delete_time;

	process_time = current_time();
	//process all the objects
	for(obj=object_list.begin(); obj!=object_list.end();obj++) 
		(*obj)->ProcessServer(zmap, ols);
	process_time = current_time() - process_time;

	//see if any pathfinding responses have come back
	//and process them
	path_time = current_time();
	ProcessPathFindingResults();
	path_time = current_time() - path_time;

	update_time = current_time();
	//check to see what updated and needs to be sent to the clients
	for(obj=object_list.begin(); obj!=object_list.end(); )
	{
		ZObject *tobj;

		//this case can cut us early
		//because it will delete this object entirely
		if((*obj)->GetSFlags().entered_target_ref_id != -1)
		{
			tobj = GetObjectFromID((*obj)->GetSFlags().entered_target_ref_id, object_list);
			RobotEnterObject((*obj), tobj);
		}

		//might want to revive it to the client first
		if((*obj)->GetSFlags().auto_repair)
		{
			(*obj)->SetHasProcessedDeath(false);
			UpdateObjectHealth((*obj));
		}

		//#134: relay on velocity change, OR periodically while a unit is moving.
		//Clients dead-reckon (SmoothMove: last_loc + velocity*elapsed) with no
		//terrain awareness, so when the server slides/blocks/re-paths a unit near
		//water without a velocity change there's no correction and the client
		//predicts it straight across impassable terrain - the "teleport across
		//water and snap back" bug. The periodic re-sync caps that drift to sub-tile.
		if((*obj)->GetSFlags().updated_velocity)
			RelayObjectLoc(*obj);
		else if((*obj)->IsMoving() && ztime.ztime >= (*obj)->GetNextLocUpdateTime())
			RelayObjectLoc(*obj);

		if((*obj)->GetSFlags().updated_waypoints)
		{
			RelayObjectWayPoints(*obj);

			//also fix minion waypoints
			(*obj)->CloneMinionWayPoints();
		}

		if((*obj)->GetSFlags().updated_route)
			RelayObjectRoute(*obj);

		if((*obj)->GetSFlags().updated_attack_object)
		{
			RelayObjectAttackObject(*obj);
		}

		if((*obj)->GetSFlags().updated_attack_object_health && (*obj)->GetAttackObject())
		{
			UpdateObjectHealth((*obj)->GetAttackObject(), (*obj)->GetRefID());
			//RelayBuildingState((*obj)->GetAttackObject());
		}

		if((*obj)->GetSFlags().updated_attack_object_driver_health && (*obj)->GetAttackObject())
		{
			UpdateObjectDriverHealth((*obj)->GetAttackObject());
		}

		if((*obj)->GetSFlags().destroy_fort_building_ref_id != -1)
		{
			tobj = GetObjectFromID((*obj)->GetSFlags().destroy_fort_building_ref_id, object_list);
			if(tobj)
			{
				tobj->SetHealth(0, zmap);
				UpdateObjectHealth(tobj);
			}
			//(*obj)->GetSFlags().destroy_fort_building->SetHealth(0, zmap);
			//UpdateObjectHealth((*obj)->GetSFlags().destroy_fort_building);
			//RelayBuildingState((*obj)->GetSFlags().destroy_fort_building);
		}

		if((*obj)->GetSFlags().fired_missile)
		{
			fire_missile_packet the_data;

			the_data.ref_id = (*obj)->GetRefID();
			the_data.x = (*obj)->GetSFlags().missile_x;
			the_data.y = (*obj)->GetSFlags().missile_y;

			server_socket.SendMessageAll(FIRE_MISSILE, (const char*)&the_data, sizeof(fire_missile_packet));
		}

		if((*obj)->GetSFlags().build_unit)
		{
			ZObject *new_obj;
			new_obj = BuildingCreateUnit(*obj, (*obj)->GetSFlags().bot, (*obj)->GetSFlags().boid);
			(*obj)->ResetProduction();
			RelayBuildingState(*obj);
			RelayObjectBuildingQueue(*obj);
			RelayObjectManufacturedSound(*obj, new_obj);

			//append rally points
			if(new_obj)
			{
				for(vector<waypoint>::iterator i=(*obj)->GetRallyPointList().begin(); i!=(*obj)->GetRallyPointList().end(); i++)
					new_obj->GetWayPointList().push_back(*i);
			}
		}

		if((*obj)->GetSFlags().repair_unit)
		{
			ZObject *new_obj;
			new_obj = BuildingRepairUnit(*obj, (*obj)->GetSFlags().rot, (*obj)->GetSFlags().roid, (*obj)->GetSFlags().rdriver_type, (*obj)->GetSFlags().rdriver_info, (*obj)->GetSFlags().rwaypoint_list);
			RelayBuildingState(*obj);
		}

		if((*obj)->GetSFlags().set_crane_anim)
		{
			crane_anim_packet the_data;

			the_data.ref_id = (*obj)->GetRefID();
			the_data.on = (*obj)->GetSFlags().crane_anim_on;
			the_data.rep_ref_id = (*obj)->GetSFlags().crane_rep_ref_id;

			server_socket.SendMessageAll(DO_CRANE_ANIM, (const char*)&the_data, sizeof(crane_anim_packet));
		}

		if((*obj)->GetSFlags().entered_repair_building_ref_id != -1)
		{
			tobj = GetObjectFromID((*obj)->GetSFlags().entered_repair_building_ref_id, object_list);
			UnitEnterRepairBuilding((*obj), tobj);
		}

		if((*obj)->GetSFlags().updated_open_lid)
		{
			set_lid_state_packet the_data;

			the_data.ref_id = (*obj)->GetRefID();
			the_data.lid_open = (*obj)->GetLidState();

			server_socket.SendMessageAll(SET_LID_OPEN, (const char*)&the_data, sizeof(set_lid_state_packet));
		}

		if((*obj)->GetSFlags().updated_grenade_amount)
		{
			RelayObjectGrenadeAmount(*obj);
		}

		if((*obj)->GetSFlags().do_pickup_grenade_anim)
		{
			int_packet the_data;

			the_data.ref_id = (*obj)->GetRefID();

			server_socket.SendMessageAll(PICKUP_GRENADE_ANIM, (const char*)&the_data, sizeof(int_packet));
		}

		if((*obj)->GetSFlags().updated_leader_grenade_amount && (*obj)->GetGroupLeader())
		{
			RelayObjectGrenadeAmount((*obj)->GetGroupLeader());
		}

		if((*obj)->GetSFlags().delete_grenade_box_ref_id != -1)
		{
			tobj = GetObjectFromID((*obj)->GetSFlags().delete_grenade_box_ref_id, object_list);
			if(tobj)
			{
				tobj->SetHealth(0, zmap);
				UpdateObjectHealth(tobj);
			}
			//(*obj)->GetSFlags().delete_grenade_box->SetHealth(0, zmap);
			//UpdateObjectHealth((*obj)->GetSFlags().delete_grenade_box);
		}

		if((*obj)->GetSFlags().portrait_anim_ref_id != -1)
		{
			RelayPortraitAnim((*obj)->GetSFlags().portrait_anim_ref_id, (*obj)->GetSFlags().portrait_anim_value);
		}

		//there is more then one way this can increment
		//so we need it here and not in the for
		obj++;
	}
	update_time = current_time() - update_time;

	//the objects push new objects into this queue, so we need to move it to the real one
	//also do CheckUnitLimitReached if required
	for(vector<ZObject*>::iterator i=new_object_list.begin(); i!=new_object_list.end(); i++)
		ols.AddObject(*i);
		//object_list.push_back(*i);
	if(new_object_list.size()) CheckUnitLimitReached();
	new_object_list.clear();

	//check for flag captures
	CheckFlagCaptures();

	whole_time = current_time() - whole_time;

	//if(whole_time > 0.1) printf("server process objects:: whole_time:%lf \t path_time:%lf \t delete_time:%lf \t process_time:%lf \t update_time:%lf\n", whole_time, path_time, delete_time, process_time, update_time);
}

void ZServer::UnitEnterRepairBuilding(ZObject *unit_obj, ZObject *rep_building_obj)
{
	char *data;
	int size;

	//checks
	if(!unit_obj) return;
	if(!rep_building_obj) return;

	if(rep_building_obj->SetRepairUnit(unit_obj))
	{
		//kill the entie
		unit_obj->DoKillMe(0);

		//anounce the animation
		rep_building_obj->CreateRepairAnimData(data, size);

		if(data)
		{
			server_socket.SendMessageAll(SET_REPAIR_ANIM, (const char*)data, size);
			free(data);
		}
	}
}

void ZServer::RobotEnterObject(ZObject *robot_obj, ZObject *dest_obj)
{
	unsigned char ot, oid;

	//checks
	if(!robot_obj) return;
	if(!dest_obj) return;

	//can someone enter the target?
	if(!dest_obj->CanBeEntered()) return;

	//set driver of target
	robot_obj->GetObjectID(ot, oid);
	dest_obj->SetDriverType(oid);

	//add leader
	dest_obj->AddDriver(robot_obj->GetHealth());

	//kill the entie
	robot_obj->DoKillMe(0);

	//is this an apc that will take the minions too?
	dest_obj->GetObjectID(ot, oid);

	if(ot == VEHICLE_OBJECT && oid == APC)
	for(vector<ZObject*>::iterator i=robot_obj->GetMinionList().begin(); i!=robot_obj->GetMinionList().end(); i++)
	{
		ZObject *minion_obj;

		minion_obj = *i;

		//add minion
		dest_obj->AddDriver(minion_obj->GetHealth());

		//kill the entie
		minion_obj->DoKillMe(0);
	}

	//change team of target
	ResetObjectTeam(dest_obj, robot_obj->GetOwner());

	//play portrait anim
	if(ot == VEHICLE_OBJECT)
		RelayPortraitAnim(dest_obj->GetRefID(), VEHICLE_CAPTURED_ANIM);
	else if(ot == CANNON_OBJECT)
		RelayPortraitAnim(dest_obj->GetRefID(), GUN_CAPTURED_ANIM);
}

void ZServer::RelayObjectManufacturedSound(ZObject *building_obj, ZObject *obj)
{
	unsigned char ot, oid;

	if(!obj) return;
	if(!building_obj) return;

	obj->GetObjectID(ot, oid);

	computer_msg_packet send_data;
	send_data.ref_id = obj->GetRefID();

	switch(ot)
	{
	case VEHICLE_OBJECT: send_data.sound = COMP_VEHICLE_SND; break;
	case ROBOT_OBJECT: send_data.sound = COMP_ROBOT_SND; break;
	case CANNON_OBJECT:
		send_data.sound = COMP_GUN_SND;
		send_data.ref_id = building_obj->GetRefID();
		break;
	default: return;
	}

	RelayTeamMessage(obj->GetOwner(), COMP_MSG, (char*)&send_data, sizeof(computer_msg_packet));
}

void ZServer::RelayObjectLoc(ZObject *obj)
{
	char *data;
	int size;

	obj->CreateLocationData(data, size);

	//send to all
	server_socket.SendMessageAll(SEND_LOC, data, size);

	free(data);

	//#134: schedule the next periodic re-sync for this unit (loc_update_int away)
	obj->MarkLocResynced(ztime.ztime);
}

void ZServer::BuildingCreateCannon(ZObject *obj, unsigned char oid)
{
	//if it stores the cannon for placement, let the people know
	if(obj->StoreBuiltCannon(oid))
	{
		RelayBuildingBuiltCannons(obj);

		//have them play the tune too
		computer_msg_packet send_data;
		send_data.ref_id = obj->GetRefID();
		send_data.sound = COMP_GUN_SND;
		RelayTeamMessage(obj->GetOwner(), COMP_MSG, (char*)&send_data, sizeof(computer_msg_packet));
	}
}

void ZServer::RelayBuildingBuiltCannons(ZObject *obj)
{
	char *data;
	int size;

	obj->CreateBuiltCannonData(data, size);

	if(!data) return;

	server_socket.SendMessageAll(SET_BUILT_CANNON_AMOUNT, (const char*)data, size);

	free(data);
}

void ZServer::ProcessChangeObjectAmount()
{
	CheckUnitLimitReached();
}

ZObject *ZServer::BuildingRepairUnit(ZObject *obj, unsigned char ot, unsigned char oid, int driver_type, vector<driver_info_s> &driver_info, vector<waypoint> &rwaypoint_list)
{
	int x, y;
	int w, h;
	int new_x, new_y;
	ZObject *new_obj;

	//get the starting cords for the new unit
	obj->GetRepairCenter(x,y);

	//make the unit
	if(ot == ROBOT_OBJECT)
		new_obj = CreateRobotGroup(oid, x, y, obj->GetOwner(), &new_object_list);
	else
		new_obj = CreateObject(ot, oid, x, y, obj->GetOwner(), &new_object_list);

	//wasn't made?
	if(!new_obj) return NULL;

	//does it have drivers?
	if(driver_info.size())
	{
		new_obj->SetDriverType(driver_type);
		new_obj->GetDrivers() = driver_info;
	}

	//shift its location
	new_obj->GetDimensionsPixel(w, h);
	new_x = (x - (w >> 1));
	new_y = (y - (h >> 1));
	new_obj->SetCords(new_x, new_y);

	//shift its minions
	for(vector<ZObject*>::iterator i=new_obj->GetMinionList().begin(); i!=new_obj->GetMinionList().end(); i++)
		(*i)->SetCords(new_x, new_y);

	//set the initial waypoint
	waypoint init_movepoint;

	obj->GetRepairEntrance(x,y);

	init_movepoint.mode = FORCE_MOVE_WP;
	init_movepoint.ref_id = -1;
	init_movepoint.x = x;
	init_movepoint.y = y;

	new_obj->GetWayPointList().push_back(init_movepoint);

	//append old waypoints too
	//new_obj->GetWayPointList() += rwaypoint_list;
	//sprintf("BuildingRepairUnit::rwaypoint_list.size():%d\n", rwaypoint_list.size());
	if(rwaypoint_list.size() > 1)
	{
		for(vector<waypoint>::iterator wp=rwaypoint_list.begin()+1;wp!=rwaypoint_list.end();wp++)
			new_obj->GetWayPointList().push_back(*wp);
	}
	

	//clone dem waypoints
	new_obj->CloneMinionWayPoints();

	//tell everyone it exists
	RelayNewObject(new_obj);

	//and the minions...
	for(vector<ZObject*>::iterator i=new_obj->GetMinionList().begin(); i!=new_obj->GetMinionList().end(); i++)
		RelayNewObject(*i);

	//tell them where it is going
	RelayObjectWayPoints(new_obj);

	//tell them who is in it
	ResetObjectTeam(new_obj, new_obj->GetOwner());

	return new_obj;
}

ZObject *ZServer::BuildingCreateUnit(ZObject *obj, unsigned char ot, unsigned char oid)
{
	int x, y;
	int w, h;
	int new_x, new_y;
	ZObject *new_obj;

	//cannons are built a little differently
	if(ot == CANNON_OBJECT)
	{
		//printf("CannonsInZone:%d\n", obj->CannonsInZone(object_list));
		if(obj->CannonsInZone(ols) < MAX_STORED_CANNONS)
			BuildingCreateCannon(obj, oid);
		return NULL;
	}

	//get the starting cords for the new unit
	obj->GetBuildingCreationPoint(x,y);

	//make the unit
	if(ot == ROBOT_OBJECT)
		new_obj = CreateRobotGroup(oid, x, y, obj->GetOwner(), &new_object_list);
	else
		new_obj = CreateObject(ot, oid, x, y, obj->GetOwner(), &new_object_list);

	//wasn't made?
	if(!new_obj) return NULL;

	//shift its location
	new_obj->GetDimensionsPixel(w, h);
	new_x = x - (w >> 1);
	new_y = y - (h >> 1);
	new_obj->SetCords(new_x, new_y);

	//shift its minions
	for(vector<ZObject*>::iterator i=new_obj->GetMinionList().begin(); i!=new_obj->GetMinionList().end(); i++)
		(*i)->SetCords(new_x, new_y);

	//set the initial waypoint
	waypoint init_movepoint;

	obj->GetBuildingCreationMovePoint(x,y);

	init_movepoint.mode = FORCE_MOVE_WP;
	init_movepoint.ref_id = -1;
	init_movepoint.x = x;
	init_movepoint.y = y;

	new_obj->GetWayPointList().push_back(init_movepoint);

	//clone dem waypoints
	new_obj->CloneMinionWayPoints();

	//tell everyone it exists
	RelayNewObject(new_obj);

	//and the minions...
	for(vector<ZObject*>::iterator i=new_obj->GetMinionList().begin(); i!=new_obj->GetMinionList().end(); i++)
		RelayNewObject(*i);

	//tell them where it is going
	RelayObjectWayPoints(new_obj);

	return new_obj;
}

void ZServer::CheckDestroyedBridge(ZObject *obj)
{
	unsigned char ot, oid;
	double &the_time = ztime.ztime;

	if(!obj) return;

	obj->GetObjectID(ot, oid);

	if(!(ot == BUILDING_OBJECT && (oid == BRIDGE_VERT || oid == BRIDGE_HORZ)))
		return;


	//kill all the robots and vehicles on the bridge right now
	for(vector<ZObject*>::iterator i=object_list.begin(); i!=object_list.end(); i++)
	{
		unsigned char iot, ioid;

		//some checks
		if((*i)->IsDestroyed()) continue;

		(*i)->GetObjectID(iot, ioid);

		//is it a robot or vehicle?
		if(!(iot == VEHICLE_OBJECT || iot == ROBOT_OBJECT)) continue;

		//does it intersect with this bridge?
		if(!(*i)->IntersectsObject(*obj)) continue;

		//destroy it then
		(*i)->SetHealth(0, zmap);

		RelayObjectDeath(*i);
	}
}

void ZServer::CheckDestroyedFort(ZObject *obj)
{
	unsigned char ot, oid;
	int team;
	double &the_time = ztime.ztime;

	if(!obj) return;

	obj->GetObjectID(ot, oid);

	if(!(ot == BUILDING_OBJECT && (oid == FORT_FRONT || oid == FORT_BACK)))
		return;

	team = obj->GetOwner();
	if(team == NULL_TEAM) return;

	//needed for all the end animations
	RelayTeamEnded(team, false);

	//destroy all the other objects in this list
	for(vector<ZObject*>::iterator i=object_list.begin(); i!=object_list.end(); i++)
	{
		unsigned char iot, ioid;

		if((*i)->GetOwner() != team) continue;
		if((*i)->IsDestroyed()) continue;
		if((*i) == obj) continue;

		(*i)->GetObjectID(iot, ioid);

		//no flags.
		if(iot == MAP_ITEM_OBJECT) continue;
		
		//destroy it then
		(*i)->SetHealth(0, zmap);

		//stop auto repairs of factories in fort territory
		//...this is fixed in DoAutoRepair()
		//if(obj->GetConnectedZone() && obj->GetConnectedZone() == (*i)->GetConnectedZone())
		//	(*i)->StopAutoRepair();

		RelayObjectDeath(*i);
	}

	//lose all the zones
	for(vector<ZObject*>::iterator i=ols.flag_olist.begin(); i!=ols.flag_olist.end(); i++)
	{
		if((*i)->GetOwner() != team) continue;

		AwardZone((OFlag*)*i, NULL_TEAM);
	}

	//annouce the news
	BroadCastNews(string("The " + team_type_string[team] + " team has been eliminated").c_str());
}

void ZServer::RelayObjectDeath(ZObject *obj, int killer_ref_id)
{
	double &the_time = ztime.ztime;
	int missile_radius, missile_damage;
	destroy_object_packet send_data_base;
	char *send_data;
	int size;
	int i;
	vector<fire_missile_info> missile_list;

	send_data_base.ref_id = obj->GetRefID();
	send_data_base.killer_ref_id = killer_ref_id;
	//send_data_base.fire_missile = obj->ServerFireTurrentMissile(send_data.missile_x, send_data.missile_y, missile_damage, missile_radius, send_data.missile_offset_time);
	missile_list = obj->ServerFireTurrentMissile(missile_damage, missile_radius);
	send_data_base.fire_missile_amount = missile_list.size();
	send_data_base.destroy_object = false;
	send_data_base.do_fire_death = (the_time - obj->GetDamagedByFireTime() < 1.5);
	send_data_base.do_missile_death = (the_time - obj->GetDamagedByMissileTime() < 1.5);

	//make data
	size = sizeof(destroy_object_packet) + (sizeof(fire_missile_info) * send_data_base.fire_missile_amount);
	send_data = (char*)malloc(size);
	memcpy(send_data, (const char*)&send_data_base, sizeof(destroy_object_packet));

	//turrent damage
	//if(send_data_base.fire_missile_amount)
	for(i=0; i<send_data_base.fire_missile_amount; i++)
	{
		//push into the send packet
		memcpy(send_data + sizeof(destroy_object_packet) + (sizeof(fire_missile_info) * i), (const char*)&missile_list[i], sizeof(fire_missile_info));

		//push into the server missile list
		damage_missile new_missile;

		new_missile.x = missile_list[i].missile_x;
		new_missile.y = missile_list[i].missile_y;
		new_missile.damage = missile_damage;
		new_missile.radius = missile_radius;
		new_missile.team = NULL_TEAM;
		new_missile.attacker_ref_id = -1;
		new_missile.attack_player_given = false;
		new_missile.target_ref_id = -1;
		//new_missile.CalcExplodeTimeTo(loc.x + (width_pix / 2), loc.y + (height_pix / 2), missile_speed);
		new_missile.explode_time = the_time + missile_list[i].missile_offset_time;

		new_damage_missile_list.push_back(new_missile);
	}

	if(obj->CanBeDestroyed())
	{
		obj->DoKillMe(the_time + LIFE_AFTER_DEATH_TIME);
		send_data_base.destroy_object = true;
	}

	//server_socket.SendMessageAll(DESTROY_OBJECT, (const char*)&send_data_base, sizeof(destroy_object_packet));
	server_socket.SendMessageAll(DESTROY_OBJECT, (const char*)send_data, size);

	//clear data
	if(send_data) free(send_data);

	//destroying an object stops it's production
	//so announce this too
	if(obj->ProducesUnits()) RelayBuildingState(obj);
}

void ZServer::RelayObjectAttackObject(ZObject *obj)
{
	char *data;
	int size;

	if(!obj) return;

	obj->CreateAttackObjectData(data, size);
	server_socket.SendMessageAll(SET_ATTACK_OBJECT, data, size);
	free(data);
}

void ZServer::UpdateObjectDriverHealth(ZObject *obj)
{
	if(obj->GetDrivers().size() && obj->GetDrivers().begin()->driver_health > 0)
	{
		//tell the clients to do the driver hit effect
		//printf("UpdateObjectDriverHealth::%d\n", obj->GetDrivers().begin()->driver_health);

		driver_hit_packet send_data;
		send_data.ref_id = obj->GetRefID();
		server_socket.SendMessageAll(DRIVER_HIT_EFFECT, (char*)&send_data, sizeof(driver_hit_packet));
	}
	else
	{
		//printf("UpdateObjectDriverHealth::dead\n");

		//say it has been sniped
		snipe_object_packet send_data;
		send_data.ref_id = obj->GetRefID();
		server_socket.SendMessageAll(SNIPE_OBJECT, (char*)&send_data, sizeof(snipe_object_packet));

		//disengage
		if(obj->Disengage())
			RelayObjectAttackObject(obj);

		//driver doesn't exist anymore
		ResetObjectTeam(obj, NULL_TEAM);

		//clear waypoints if there are any
		if(obj->GetWayPointList().size())
		{
			obj->GetWayPointList().clear();

			//let folks know about the waypoint updates
			RelayObjectWayPoints(obj);

			//stop movement
			if(obj->StopMove()) RelayObjectLoc(obj);
		}

		//all objects attacking this obj must quit
		vector<ZObject*>::iterator o;
		for(o=object_list.begin(); o!=object_list.end();o++)
		{
			//are we currently attacking this object? then stop
			if((*o)->GetAttackObject() == obj)
			{
				(*o)->Disengage();
				RelayObjectAttackObject((*o));
			}

			//do we have a waypoint looking to kill just this target?
			if((*o)->GetWayPointList().size() && 
				((*o)->GetWayPointList().begin()->mode == ATTACK_WP || (*o)->GetWayPointList().begin()->mode == AGRO_WP) &&
				(*o)->GetWayPointList().begin()->ref_id == obj->GetRefID())
			{
				//kill the waypoint
				(*o)->GetWayPointList().erase((*o)->GetWayPointList().begin());

				//let folks know about the waypoint updates
				RelayObjectWayPoints((*o));

				//stop movement
				if((*o)->StopMove()) RelayObjectLoc(*o);
			}
		}
	}
}

void ZServer::UpdateObjectHealth(ZObject *obj, int attacker_ref_id)
{
	double &the_time = ztime.ztime;

	if(!obj) return;

	if(obj->IsDestroyed() && !obj->HasProcessedDeath())
	{
		obj->SetHasProcessedDeath(true);

		RelayObjectDeath(obj, attacker_ref_id);

		CheckDestroyedFort(obj);
		CheckDestroyedBridge(obj);

		CheckNoUnitsDestroyFort(obj->GetOwner());

		//obj->SetDestroyMapImpassables(zmap);
	}
	else
	{
		//object_health_packet send_data;
		//send_data.ref_id = obj->GetRefID();
		//send_data.health = obj->GetHealth();
		//server_socket.SendMessageAll(UPDATE_HEALTH, (const char*)&send_data, sizeof(object_health_packet));

		RelayObjectHealth(obj);
	}

	//if it is a building, then new state info needs to go out
	RelayBuildingState(obj);
}

void ZServer::RelayObjectHealth(ZObject *obj, int player)
{
	object_health_packet send_data;

	if(!obj) return;

	send_data.ref_id = obj->GetRefID();
	send_data.health = obj->GetHealth();

	//send data
	if(player == -1)
		server_socket.SendMessageAll(UPDATE_HEALTH, (const char*)&send_data, sizeof(object_health_packet));
	else
		server_socket.SendMessage(player, UPDATE_HEALTH, (const char*)&send_data, sizeof(object_health_packet));
}

void ZServer::CheckNoUnitsDestroyFort(int team)
{
	double &the_time = ztime.ztime;

	if(team == NULL_TEAM) return;

	//leave if we find a unit in this team that is alive
	for(vector<ZObject*>::iterator obj=ols.passive_engagable_olist.begin(); obj!=ols.passive_engagable_olist.end(); obj++)
	{
		unsigned char ot, oid;
		
		(*obj)->GetObjectID(ot, oid);

		//only leave the function
		//if we find an alive unit on our team
		if((*obj)->GetOwner() != team) continue;
		if(!(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT)) continue;
		if((*obj)->IsDestroyed()) continue;

		return;
	}

	//ok destroy all the forts
	for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
	{
		unsigned char ot, oid;
		
		(*obj)->GetObjectID(ot, oid);

		if((*obj)->GetOwner() != team) continue;
		if(!(ot == BUILDING_OBJECT && (oid == FORT_FRONT || oid == FORT_BACK))) continue;
		if((*obj)->IsDestroyed()) continue;

		//destroy it then
		(*obj)->SetHealth(0, zmap);

		CheckDestroyedFort(*obj);

		RelayObjectDeath(*obj);
	}
}

void ZServer::CheckFlagCaptures()
{
	static double next_time = 0;
	double &the_time = ztime.ztime;

	if(the_time > next_time)
	{
		vector<ZObject*>::iterator f, o;

		next_time = the_time + 0.2;

		for(f=ols.flag_olist.begin();f!=ols.flag_olist.end();f++)
		{
			// Find which team(s) have a mobile unit standing on this flag. A
			// flag is only captured when exactly ONE team occupies it (and it
			// isn't already the owner). If two or more teams contest it the
			// ownership holds — otherwise a flag touched by both sides strobes
			// between them every cycle, re-triggering the capture jingles.
			team_type contender = NULL_TEAM;
			ZObject *contender_obj = NULL;
			bool contested = false;

			for(o=ols.mobile_olist.begin();o!=ols.mobile_olist.end();o++)
			{
				unsigned char ot, oid;
				team_type o_team = (*o)->GetOwner();

				if(o_team == NULL_TEAM) continue;

				(*o)->GetObjectID(ot, oid);

				//only get mobile units
				if(!(ot == VEHICLE_OBJECT || ot == ROBOT_OBJECT)) continue;

				//they intersect?
				if(!(*f)->IntersectsObject(**o)) continue;

				if(contender == NULL_TEAM)
				{
					contender = o_team;
					contender_obj = *o;
				}
				else if(o_team != contender)
				{
					//a second team is also present → contested, hold ownership
					contested = true;
					break;
				}
			}

			//exactly one team present and it isn't the current owner: capture
			if(!contested && contender != NULL_TEAM && contender != (*f)->GetOwner())
				AwardZone((OFlag*)*f, contender_obj);
		}
	}
}

void ZServer::AwardZone(OFlag *flag, ZObject *conquerer)
{
	RelayPortraitAnim(conquerer->GetRefID(), TERRITORY_TAKEN_ANIM);
	AwardZone(flag, conquerer->GetOwner());
}

void ZServer::AwardZone(OFlag *flag, team_type new_team)
{
	team_type old_team;
	vector<ZObject*>::iterator i;

	old_team = flag->GetLinkedZone()->owner;
	//new_team = conquerer->GetOwner();

	//set the flags team
	ResetObjectTeam(flag, new_team);

	//set all its buildings teams
	for(i=flag->GetLinkedObjects().begin();i!=flag->GetLinkedObjects().end();i++)
	{
		ResetObjectTeam(*i, new_team);
		
		//start default production
		if((*i)->SetBuildingDefaultProduction())
			RelayBuildingState(*i);
	}

	//set the zones team
	flag->GetLinkedZone()->owner = new_team;

	//send the zone info to everyone
	{
		zone_info_packet packet_info;

		packet_info.zone_number = flag->GetLinkedZone()->id;
		packet_info.owner = flag->GetLinkedZone()->owner;

		server_socket.SendMessageAll(SET_ZONE_INFO, (char*)&packet_info, sizeof(zone_info_packet));
	}

	//tell them to play a tune
	if(old_team != NULL_TEAM)
	{
		computer_msg_packet send_data;
		send_data.ref_id = -1;
		send_data.sound = COMP_TERRITORY_LOST_SND;

		RelayTeamMessage(old_team, COMP_MSG, (char*)&send_data, sizeof(computer_msg_packet));
	}

	if(flag->HasRadar())
	{
		computer_msg_packet send_data;
		send_data.ref_id = -1;
		send_data.sound = COMP_RADAR_ACTIVATED_SND;
		RelayTeamMessage(new_team, COMP_MSG, (char*)&send_data, sizeof(computer_msg_packet));
	}

	//ok do this
	ResetZoneOwnagePercentages(true);
}

void ZServer::RemoveObjectFromGroup(ZObject *obj)
{
	char *data;
	int size;

	if(!obj->IsApartOfAGroup()) return;

	if(obj->GetGroupLeader())
	{
		//it has a group leader so remove itself from the leaders list
		obj->GetGroupLeader()->RemoveGroupMinion(obj);

		//update all on the leaders new group info
		RelayObjectGroupInfo(obj->GetGroupLeader());
		//obj->GetGroupLeader()->CreateGroupInfoData(data, size);
		//if(data)
		//{
		//	server_socket.SendMessageAll(OBJECT_GROUP_INFO, data, size);
		//	free(data);
		//}

		//update all on this objects info
	}
	else if(obj->GetMinionList().size())
	{
		//it is a group leader
		ZObject *new_leader = NULL;

		//pick the new leader
		for(vector<ZObject*>::iterator i=obj->GetMinionList().begin(); i!=obj->GetMinionList().end(); i++)
			if(*i)
			{
				new_leader = *i;
				break;
			}

		if(new_leader)
		{
			//tell everyone the new leader
			for(vector<ZObject*>::iterator i=obj->GetMinionList().begin(); i!=obj->GetMinionList().end(); i++)
				if(*i) (*i)->SetGroupLeader(new_leader);

			//clear out new leader info
			new_leader->ClearGroupInfo();

			//set up new_leader's minion list
			for(vector<ZObject*>::iterator i=obj->GetMinionList().begin(); i!=obj->GetMinionList().end(); i++)
				if(*i) new_leader->AddGroupMinion(*i);

			//#182: squad grenades are carried by the leader - hand them to the new
			//leader so the squad doesn't lose its grenades when the leader dies.
			if(obj->GetGrenadeAmount())
			{
				new_leader->SetGrenadeAmount(new_leader->GetGrenadeAmount() + obj->GetGrenadeAmount());
				obj->SetGrenadeAmount(0);
				RelayObjectGrenadeAmount(new_leader);
			}

			//send out new leaders info
			RelayObjectGroupInfo(new_leader);
			//new_leader->CreateGroupInfoData(data, size);
			//if(data)
			//{
			//	server_socket.SendMessageAll(OBJECT_GROUP_INFO, data, size);
			//	free(data);
			//}

			//send out minions new info
			for(vector<ZObject*>::iterator i=new_leader->GetMinionList().begin(); i!=new_leader->GetMinionList().end(); i++)
				if(*i)
			{
				RelayObjectGroupInfo(*i);
				//(*i)->CreateGroupInfoData(data, size);
				//if(data)
				//{
				//	server_socket.SendMessageAll(OBJECT_GROUP_INFO, data, size);
				//	free(data);
				//}
			}

			//give new leader the grenades
			if(obj->GetGrenadeAmount())
			{
				new_leader->SetGrenadeAmount(obj->GetGrenadeAmount());
				RelayObjectGrenadeAmount(new_leader);
			}
		}
	}

	//now do its stuff
	obj->ClearGroupInfo();
	RelayObjectGroupInfo(obj);
	//obj->CreateGroupInfoData(data, size);
	//if(data)
	//{
	//	server_socket.SendMessageAll(OBJECT_GROUP_INFO, data, size);
	//	free(data);
	//}
}

vector<ZObject*>::iterator ZServer::DeleteObject(vector<ZObject*>::iterator obj)
{
	vector<ZObject*>::iterator ret;
	int ref_id;
	ZObject *dobj;

	dobj = *obj;

	//clean up group stuff?
	RemoveObjectFromGroup(dobj);

	//clean up map
	dobj->UnSetMapImpassables(zmap);

	ref_id = dobj->GetRefID();

	//now make sure no other part of the server is still pointing to this object
	for(vector<ZObject*>::iterator o=object_list.begin();o!=object_list.end();o++)
		(*o)->RemoveObject(dobj);

	//make the deletion
	delete *obj;
	ret = object_list.erase(obj);

	//clean up server olists
	ols.RemoveObject(dobj);

	//do this (mainly so production of units can start again)
	CheckUnitLimitReached();

	//tell everyone it is deleted
	server_socket.SendMessageAll(DELETE_OBJECT, (char*)&ref_id, sizeof(int));

	return ret;
}

void ZServer::DeleteObject(ZObject *obj)
{
	vector<ZObject*>::iterator i;

	for(i=object_list.begin();i!=object_list.end();i++)
		if(obj == *i)
		{
			DeleteObject(i);
			break;
		}
}

void ZServer::ResetObjectTeam(ZObject *obj, team_type new_team)
{
	//object_team_packet packet_info;
	//char *send_data;
	char *data;
	int size;

	obj->SetOwner(new_team);

	//packet_info.ref_id = obj->GetRefID();
	//packet_info.owner = obj->GetOwner();
	//packet_info.driver_type = obj->GetDriver();

	obj->CreateTeamData(data, size);

	server_socket.SendMessageAll(SET_OBJECT_TEAM, data, size);
	//server_socket.SendMessageAll(SET_OBJECT_TEAM, (char*)&packet_info, sizeof(object_team_packet));

	if(data) free(data);

	//should need to be here
	ProcessChangeObjectAmount();
}

void ZServer::SetMapName(string map_name_)
{
	map_name = map_name_;
}

void ZServer::SetMapList(string map_list_name_)
{
	map_list_name = map_list_name_;
}

void ZServer::SetSettingsFilename(string settings_filename_)
{
	settings_filename = settings_filename_;
}

void ZServer::SetPerpetualSettingsFilename(string p_settings_filename_)
{
	p_settings_filename = p_settings_filename_;
}

void ZServer::SendNews(int player, const char* message, char r, char g, char b)
{
	char *data;
   int message_size = strlen(message) + 1;
   
   if(message_size <= 1) return;

   data = (char*)malloc(message_size+3);
   
   memcpy(data, &r, 1);
   memcpy(data+1, &g, 1);
   memcpy(data+2, &b, 1);
   memcpy(data+3, message, message_size);
   
   server_socket.SendMessage(player, NEWS_EVENT, data, message_size+3);

   free(data);
}

void ZServer::BroadCastNews(const char* message, char r, char g, char b)
{
   int i, max;
   
   max = server_socket.PlayersConnected();
   for(i=0;i<max;i++)
      SendNews(i, message, r, g, b);
}

void ZServer::RelayObjectRallyPoints(ZObject *obj, int player)
{
	char *data;
	int size;

	//sanity
	if(!obj) return;

	//it even do rally points?
	if(!obj->CanSetRallypoints()) return;

	//get data
	CreateWaypointSendData(obj->GetRefID(), obj->GetRallyPointList(), data, size);

	//any data made?
	if(!data) return;

	//send data
	if(player == -1)
		server_socket.SendMessageAll(SEND_RALLYPOINTS, data, size);
	else
		server_socket.SendMessage(player, SEND_RALLYPOINTS, data, size);

	//createdwaypoint data must be freed
	free(data);
}

void ZServer::RelayObjectBuildingQueue(ZObject *obj, int player)
{
	char *data;
	int size;

	if(!obj) return;

	//building queue info packet
	obj->CreateBuildingQueueData(data, size);
	
	//not made?
	if(!data) return;

	//send data
	if(player == -1)
		server_socket.SendMessageAll(SET_BUILDING_QUEUE_LIST, data, size);
	else
		server_socket.SendMessage(player, SET_BUILDING_QUEUE_LIST, data, size);

	//data must be freed
	free(data);
}

void ZServer::RelayObjectGroupInfo(ZObject *obj, int player)
{
	char *data;
	int size;

	if(!obj) return;

	obj->CreateGroupInfoData(data, size);

	//not made?
	if(!data) return;

	//send data
	if(player == -1)
		server_socket.SendMessageAll(OBJECT_GROUP_INFO, data, size);
	else
		server_socket.SendMessage(player, OBJECT_GROUP_INFO, data, size);

	//data must be freed
	free(data);
}

void ZServer::RelayVersion(int player)
{
	version_packet packet;

	//check
	if(strlen(GAME_VERSION) + 1 >= MAX_VERSION_PACKET_CHARS)
	{
		printf("ZServer::RelayVersion: '%s' too large to fit in a %d char array\n", GAME_VERSION, MAX_VERSION_PACKET_CHARS);
		return;
	}

	strcpy(packet.version, GAME_VERSION);

	if(player == -1)
		server_socket.SendMessageAll(GIVE_VERSION, (char*)&packet, sizeof(version_packet));
	else
		server_socket.SendMessage(player, GIVE_VERSION, (char*)&packet, sizeof(version_packet));
}

void ZServer::RelayObjectWayPoints(ZObject *obj)
{
	char *data;
	int size;

	//sanity
	if(!obj) return;

	//get data
	CreateWaypointSendData(obj->GetRefID(), obj->GetWayPointList(), data, size);

	//any data made?
	if(!data) return;

	//send data
	RelayTeamMessage(obj->GetOwner(), SEND_WAYPOINTS, data, size);

	//createdwaypoint data must be freed
	free(data);
}

void ZServer::RelayObjectRoute(ZObject *obj)
{
	char *data;
	int size;
	vector<ZPath_Finding_AStar::pf_point> route;

	//sanity
	if(!obj) return;

	//the A* route the unit is actually walking; the owning player's client
	//threads the waypoint path line through it (original-Z style). An empty
	//route is relayed too - it tells the client to fall back to a straight line.
	obj->GetRemainingRoute(route);

	size = 8 + ((int)route.size() * 8);
	data = (char*)malloc(size);

	//header: ref id, then the number of route points
	PacketSetInt(data, 0, obj->GetRefID());
	PacketSetInt(data, 4, (int)route.size());

	{
		int off = 8;

		for(vector<ZPath_Finding_AStar::pf_point>::iterator i=route.begin(); i!=route.end(); ++i)
		{
			PacketSetInt(data, off, i->x); off += 4;
			PacketSetInt(data, off, i->y); off += 4;
		}
	}

	RelayTeamMessage(obj->GetOwner(), SEND_UNIT_ROUTE, data, size);

	free(data);
}

void ZServer::RelayTeamMessage(team_type the_team, int pack_id, const char *data, int size)
{
	int i, max;

	max = server_socket.PlayersConnected();
	for(i=0;i<max;i++)
		if(player_info[i].team == the_team)
			server_socket.SendMessage(i, pack_id, data, size);
}

void ZServer::RelayBuildingState(ZObject *obj, int player)
{
	char *data;
	int size;

	//building info packet
	obj->CreateBuildingStateData(data, size);
	if(data)
	{
		if(player == -1)
			server_socket.SendMessageAll(SET_BUILDING_STATE, data, size);
		else
			server_socket.SendMessage(player, SET_BUILDING_STATE, data, size);

		free(data);
	}

	//repair anim info packet
	obj->CreateRepairAnimData(data, size);
	if(data)
	{
		if(player == -1)
			server_socket.SendMessageAll(SET_REPAIR_ANIM, data, size);
		else
			server_socket.SendMessage(player, SET_REPAIR_ANIM, data, size);

		free(data);
	}

	//send queue info
	RelayObjectBuildingQueue(obj, player);
}

void ZServer::RelayNewObject(ZObject *obj, int player)
{
	object_init_packet object_info;

	if(!obj) return;

	//pack the info
	obj->GetCords(object_info.x, object_info.y);
	obj->GetObjectID(object_info.object_type, object_info.object_id);
	object_info.owner = obj->GetOwner();
	object_info.ref_id = obj->GetRefID();
	object_info.blevel = obj->GetLevel();
	object_info.extra_links = obj->GetExtraLinks();
	object_info.health = obj->GetHealth();

	//send it
	if(player == -1)
		server_socket.SendMessageAll(ADD_NEW_OBJECT, (char*)&object_info, sizeof(object_init_packet));
	else
		server_socket.SendMessage(player, ADD_NEW_OBJECT, (char*)&object_info, sizeof(object_init_packet));

	//send minion info
	RelayObjectGroupInfo(obj, player);
	//{
	//	char *data;
	//	int size;

	//	obj->CreateGroupInfoData(data, size);

	//	if(data)
	//	{
	//		if(player == -1)
	//			server_socket.SendMessageAll(OBJECT_GROUP_INFO, data, size);
	//		else
	//			server_socket.SendMessage(player, OBJECT_GROUP_INFO, data, size);

	//		free(data);
	//	}
	//}
}

void ZServer::CheckObjectWaypoints(ZObject *obj)
{
	unsigned char ot, oid;
	ZObject *aobj;

	obj->GetObjectID(ot, oid);

	for(vector<waypoint>::iterator wp=obj->GetWayPointList().begin(); wp!=obj->GetWayPointList().end(); )
	{
		//clients are not allowed to set forcemove waypoints
		if(wp->mode == FORCE_MOVE_WP) wp->mode = MOVE_WP;

		//clients are not allowed to set agro waypoints
		if(wp->mode == AGRO_WP) wp->mode = ATTACK_WP;

		//attacking an object that can only be attacked by explosions?
		if(wp->mode == ATTACK_WP)
		{
			aobj = GetObjectFromID(wp->ref_id, object_list);

			if(!aobj)
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			if(!obj->HasExplosives() && aobj->AttackedOnlyByExplosives())
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			if(!obj->CanAttack())
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

		}

		//entering ok?
		if(wp->mode == ENTER_WP)
		{
			//this a robot?
			if(ot != ROBOT_OBJECT)
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			//target exist?
			aobj = GetObjectFromID(wp->ref_id, object_list);
			if(!aobj)
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			//can the target be entered?
			if(!aobj->CanBeEntered())
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}
		}

		if(wp->mode == CRANE_REPAIR_WP)
		{
			//it a crane?
			if(!(ot == VEHICLE_OBJECT && oid == CRANE))
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			//target exist?
			aobj = GetObjectFromID(wp->ref_id, object_list);
			if(!aobj)
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			//can it repair that target?
			if(!aobj->CanBeRepairedByCrane(obj->GetOwner()))
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}
		}
	
		if(wp->mode == UNIT_REPAIR_WP)
		{
			//can it be repaired?
			if(!obj->CanBeRepaired())
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			//target exist?
			aobj = GetObjectFromID(wp->ref_id, object_list);
			if(!aobj)
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}

			//can the target repair it?
			if(!aobj->CanRepairUnit(obj->GetOwner()))
			{
				wp = obj->GetWayPointList().erase(wp);
				continue;
			}
		}


		//bad mode?
		if(wp->mode < 0 || wp->mode >= MAX_WAYPOINT_MODES)
		{
			wp = obj->GetWayPointList().erase(wp);
			continue;
		}
		
		wp++;
	}
}

void ZServer::ResetZoneOwnagePercentages(bool notify_players)
{
	int i;
	int zone_ownage[MAX_TEAM_TYPES];

	//special case
	if(!ols.flag_olist.size())
	{
		for(i=0;i<MAX_TEAM_TYPES;i++)
			team_zone_percentage[i] = 0;

		return;
	}

	//clear
	for(i=0;i<MAX_TEAM_TYPES;i++)
			zone_ownage[i] = 0;

	//tally
	for(vector<ZObject*>::iterator of=ols.flag_olist.begin(); of!=ols.flag_olist.end(); of++)
		zone_ownage[(*of)->GetOwner()]++;

	//percentage
	for(i=0;i<MAX_TEAM_TYPES;i++)
			team_zone_percentage[i] = 1.0 * zone_ownage[i] / ols.flag_olist.size();

	//tell all the buildings to redo their build orders
	for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
	{
		if((*obj)->ResetBuildTime(team_zone_percentage[(*obj)->GetOwner()]) && notify_players)
			RelayBuildingState(*obj);;
	}
}

bool ZServer::LoginPlayer(int player, ZMysqlUser &user)
{
	if(!psettings.use_database)
		return false;

	if(player_info[player].logged_in)
	{
		SendNews(player, "login error: please log off first", 0, 0, 0);
		return false;
	}

	//logout others
	LogoutOthers(user.tabID);

	player_info[player].name = user.username;
	player_info[player].db_id = user.tabID;
	player_info[player].activated = user.activated;
	player_info[player].voting_power = user.voting_power;
	player_info[player].total_games = user.total_games;
	player_info[player].logged_in = true;
	player_info[player].last_time = time(0);

	if(psettings.use_mysql)
	{
		string err_msg;

		if(!zmysql.UpdateUserVariable(err_msg, user.tabID, "last_time", time(0)))
			printf("mysql error: %s\n", err_msg.c_str());

		if(!zmysql.UpdateUserVariable(err_msg, user.tabID, "last_ip", player_info[player].ip))
			printf("mysql error: %s\n", err_msg.c_str());
	}

	//SendNews(player, string("Welcome " + player_info[player].name).c_str(), 0, 0, 0);

	BroadCastNews(string(player_info[player].name + " logged in").c_str());

	//tell everyone
	RelayLPlayerName(player);
	RelayLPlayerLoginInfo(player);
	RelayLPlayerVoteChoice(player);

	//check history stuff
	CheckOnlineHistoryPlayerCount();

	//check vote stuff
	CheckVote();

	//tell them to (or not) display the login menu
	SendPlayerLoginRequired(player);

	return true;
}

bool ZServer::LogoutPlayer(int player, bool connection_exists)
{
	if(!psettings.use_database)
		return false;

	if(player_info[player].logged_in)
	{
		//append total_time
		{
			string err_msg;

			if(!zmysql.IncreaseUserVariable(err_msg, player_info[player].db_id, "total_time", time(0) - player_info[player].last_time))
				printf("mysql error: %s\n", err_msg.c_str());
		}

		//SendNews(player, string("Goodbye " + player_info[player].name).c_str(), 0, 0, 0);

		BroadCastNews(string(player_info[player].name + " logged out").c_str());

		player_info[player].logout();

		//tell everyone
		RelayLPlayerName(player);
		RelayLPlayerLoginInfo(player);
		RelayLPlayerVoteChoice(player);

		//check vote stuff
		CheckVote();

		//tell them to (or not) display the login menu
		if(connection_exists) SendPlayerLoginRequired(player);
	}
	//else
	//	SendNews(player, "logout error: not logged in", 0, 0, 0);

	return true;
}

void ZServer::LogoutOthers(int db_id)
{
	for(int i=0; i<player_info.size(); i++)
		if(player_info[i].logged_in && player_info[i].db_id == db_id)
		{
			SendNews(i, "warning: someone else has logged in with your user", 0, 0, 0);
			LogoutPlayer(i);
		}

}

void ZServer::RelayLAdd(int player, int to_player)
{
	add_remove_player_packet packet;

	packet.p_id = player_info[player].p_id;

	//add it
	if(to_player == -1)
		server_socket.SendMessageAll(ADD_LPLAYER, (char*)&packet, sizeof(add_remove_player_packet));
	else
		server_socket.SendMessage(to_player, ADD_LPLAYER, (char*)&packet, sizeof(add_remove_player_packet));
}

void ZServer::RelayLPlayerName(int player, int to_player)
{
	char *data;
	int size;

	size = sizeof(int) + player_info[player].name.size() + 1;
	data = (char*)malloc(size);

	memcpy(data, &(player_info[player].p_id), sizeof(int));
	memcpy(data+sizeof(int), player_info[player].name.c_str(), player_info[player].name.size());
	*(data+sizeof(int)+player_info[player].name.size()) = 0;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_NAME, data, size);
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_NAME, data, size);

	free(data);
}

void ZServer::RelayLPlayerTeam(int player, int to_player)
{
	set_player_int_packet packet;

	packet.p_id = player_info[player].p_id;
	packet.value = player_info[player].team;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_TEAM, (char*)&packet, sizeof(set_player_int_packet));
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_TEAM, (char*)&packet, sizeof(set_player_int_packet));
}

void ZServer::RelayLPlayerMode(int player, int to_player)
{
	set_player_int_packet packet;

	packet.p_id = player_info[player].p_id;
	packet.value = player_info[player].mode;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_MODE, (char*)&packet, sizeof(set_player_int_packet));
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_MODE, (char*)&packet, sizeof(set_player_int_packet));
}

void ZServer::RelayLPlayerIgnored(int player, int to_player)
{
	set_player_int_packet packet;

	packet.p_id = player_info[player].p_id;
	packet.value = player_info[player].ignored;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_IGNORED, (char*)&packet, sizeof(set_player_int_packet));
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_IGNORED, (char*)&packet, sizeof(set_player_int_packet));
}

void ZServer::RelayLPlayerReady(int player, int to_player)
{
	set_player_int_packet packet;

	packet.p_id = player_info[player].p_id;
	packet.value = player_info[player].ready;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_READY, (char*)&packet, sizeof(set_player_int_packet));
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_READY, (char*)&packet, sizeof(set_player_int_packet));
}

// Matchmaking lobby: once every human in the match has clicked "I'm ready",
// un-pause for everyone - provided there's someone to play against (>=2 humans,
// or >=1 bot for solo practice). No one starts truly alone; bots don't gate the
// start. No-op if the game is already running.
void ZServer::CheckAutoStart()
{
	if(!ztime.IsPaused()) return;

	int humans = 0, ready = 0, bots = 0;
	for(vector<p_info>::iterator i = player_info.begin(); i != player_info.end(); i++)
	{
		if(i->mode == PLAYER_MODE)
		{
			humans++;
			if(i->ready) ready++;
		}
		else if(i->mode == BOT_MODE && !i->ignored)
			bots++;
	}

	bool all_ready = (humans >= 1 && ready == humans);

	// Nobody to play against yet (one human, no bots) - cancel any countdown, wait.
	if(!all_ready || (humans < 2 && bots == 0))
	{
		auto_start_deadline = 0;
		return;
	}

	int capacity = MapPlayerCapacity();

	// Full of humans, or a bot is already present (practice / countdown filled) ->
	// start now.
	if(humans >= capacity || bots > 0)
	{
		printf("ZServer: all ready (%d humans, %d bots, cap %d) - starting\n", humans, bots, capacity);
		auto_start_deadline = 0;
		ResumeGame();
		return;
	}

	// All humans ready but slots remain and no bots: count down (wall-clock, since
	// the game is paused), then fill the empty slots with bots and start - so a 2/4
	// map doesn't sit forever waiting for a 3rd and 4th human.
	int secs = getenv("ZOD_LOBBY_COUNTDOWN_SECS") ? atoi(getenv("ZOD_LOBBY_COUNTDOWN_SECS")) : 30;
	double now = current_time();
	if(auto_start_deadline == 0)
	{
		auto_start_deadline = now + secs;
		char msg[96];
		snprintf(msg, sizeof(msg), "all ready - starting in %ds (or when %d players join)", secs, capacity);
		BroadCastNews(msg);
	}
	else if(now >= auto_start_deadline)
	{
		printf("ZServer: countdown done - filling %d empty slot(s) with bots, starting\n", capacity - humans);
		FillEmptySlotsWithBots();
		auto_start_deadline = 0;
		ResumeGame();
	}
}

// Number of teams that have a fort on the loaded map = how many players it seats.
int ZServer::MapPlayerCapacity()
{
	bool team_has_fort[MAX_TEAM_TYPES];
	for(int t = 0; t < MAX_TEAM_TYPES; t++) team_has_fort[t] = false;

	for(vector<ZObject*>::iterator i = object_list.begin(); i != object_list.end(); i++)
	{
		int owner = (*i)->GetOwner();
		if(owner < 1 || owner >= MAX_TEAM_TYPES) continue;
		unsigned char ot, oid;
		(*i)->GetObjectID(ot, oid);
		if(ot == BUILDING_OBJECT && (oid == FORT_FRONT || oid == FORT_BACK))
			team_has_fort[owner] = true;
	}

	int n = 0;
	for(int t = 0; t < MAX_TEAM_TYPES; t++) if(team_has_fort[t]) n++;
	return n;
}

//#249: decide the fort team a multiplayer joiner actually gets. Two clients
//joining a match both send their launch team (the same default for everyone, or
//NULL_TEAM) and ChangePlayerTeam never checked for collisions - so they ended up
//sharing one fort while the other side sat unowned ("no team to control"). Honour
//the requested team only if it's an unclaimed fort team; otherwise hand out the
//lowest free fort team. exclude_player skips the asker's own slot so re-claiming
//the team you already hold is a no-op.
team_type ZServer::AssignableFortTeam(int requested, int exclude_player)
{
	bool team_has_fort[MAX_TEAM_TYPES], team_taken[MAX_TEAM_TYPES];
	for(int t = 0; t < MAX_TEAM_TYPES; t++) { team_has_fort[t] = false; team_taken[t] = false; }

	for(vector<ZObject*>::iterator i = object_list.begin(); i != object_list.end(); i++)
	{
		int owner = (*i)->GetOwner();
		if(owner < 1 || owner >= MAX_TEAM_TYPES) continue;
		unsigned char ot, oid;
		(*i)->GetObjectID(ot, oid);
		if(ot == BUILDING_OBJECT && (oid == FORT_FRONT || oid == FORT_BACK))
			team_has_fort[owner] = true;
	}

	for(size_t i = 0; i < player_info.size(); i++)
	{
		if((int)i == exclude_player) continue;
		int t = player_info[i].team;
		if(t < 1 || t >= MAX_TEAM_TYPES) continue;
		if(player_info[i].mode == PLAYER_MODE || (player_info[i].mode == BOT_MODE && !player_info[i].ignored))
			team_taken[t] = true;
	}

	if(requested >= 1 && requested < MAX_TEAM_TYPES &&
	   team_has_fort[requested] && !team_taken[requested] && !bot_thread[requested])
		return (team_type)requested;

	for(int t = 1; t < MAX_TEAM_TYPES; t++)
		if(team_has_fort[t] && !team_taken[t] && !bot_thread[t])
			return (team_type)t;

	return NULL_TEAM;
}

// Start a bot for every fort-team that has no player (human or bot) yet - used to
// fill a not-full lobby when the countdown expires.
void ZServer::FillEmptySlotsWithBots()
{
	bool team_has_fort[MAX_TEAM_TYPES], team_taken[MAX_TEAM_TYPES];
	for(int t = 0; t < MAX_TEAM_TYPES; t++) { team_has_fort[t] = false; team_taken[t] = false; }

	for(vector<ZObject*>::iterator i = object_list.begin(); i != object_list.end(); i++)
	{
		int owner = (*i)->GetOwner();
		if(owner < 1 || owner >= MAX_TEAM_TYPES) continue;
		unsigned char ot, oid;
		(*i)->GetObjectID(ot, oid);
		if(ot == BUILDING_OBJECT && (oid == FORT_FRONT || oid == FORT_BACK))
			team_has_fort[owner] = true;
	}

	for(size_t i = 0; i < player_info.size(); i++)
	{
		int t = player_info[i].team;
		if(t < 1 || t >= MAX_TEAM_TYPES) continue;
		if(player_info[i].mode == PLAYER_MODE || (player_info[i].mode == BOT_MODE && !player_info[i].ignored))
			team_taken[t] = true;
	}

	for(int t = 0; t < MAX_TEAM_TYPES; t++)
		if(team_has_fort[t] && !team_taken[t] && !bot_thread[t])
			StartBot(t);
}

void ZServer::RelayLPlayerLoginInfo(int player, int to_player)
{
	set_player_loginfo_packet packet;

	packet.p_id = player_info[player].p_id;
	packet.db_id = player_info[player].db_id;
	packet.voting_power = player_info[player].voting_power;
	packet.total_games = player_info[player].total_games;
	packet.activated = player_info[player].activated;
	packet.logged_in = player_info[player].logged_in;
	packet.bot_logged_in = player_info[player].bot_logged_in;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_LOGINFO, (char*)&packet, sizeof(set_player_loginfo_packet));
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_LOGINFO, (char*)&packet, sizeof(set_player_loginfo_packet));
}

void ZServer::RelayLPlayerVoteChoice(int player, int to_player)
{
	set_player_int_packet packet;

	packet.p_id = player_info[player].p_id;
	packet.value = player_info[player].vote_choice;

	if(to_player == -1)
		server_socket.SendMessageAll(SET_LPLAYER_VOTEINFO, (char*)&packet, sizeof(set_player_int_packet));
	else
		server_socket.SendMessage(to_player, SET_LPLAYER_VOTEINFO, (char*)&packet, sizeof(set_player_int_packet));
}

bool ZServer::LoginCheckDenied(int player)
{
	return (psettings.require_login && !player_info[player].logged_in && !player_info[player].bot_logged_in);
}

bool ZServer::ActivationCheckPassed(int player)
{
	if(!psettings.require_login) return true;
	if(psettings.ignore_activation) return true;
	if(player_info[player].bot_logged_in) return true;
	if(player_info[player].logged_in && player_info[player].activated) return true;

	return false;
}

void ZServer::RelayTeamsWonEnded()
{
	bool team_won[MAX_TEAM_TYPES];

	//clear
	for(int i=0;i<MAX_TEAM_TYPES;i++)
		team_won[i] = false;

	//populate team_won[]
	for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
	{
		unsigned char ot, oid;
		
		(*obj)->GetObjectID(ot, oid);

		if(!(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT)) continue;

		team_won[(*obj)->GetOwner()] = true;
	}

	for(int i=RED_TEAM;i<MAX_TEAM_TYPES;i++)
		if(team_won[i])
			RelayTeamEnded(i, true);
}

void ZServer::UpdateUsersWinLoses()
{
	bool team_won[MAX_TEAM_TYPES];

	if(!psettings.use_database) return;
	if(!psettings.use_mysql) return;

	//clear
	for(int i=0;i<MAX_TEAM_TYPES;i++)
		team_won[i] = false;

	//populate team_won[]
	for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
	{
		unsigned char ot, oid;
		
		(*obj)->GetObjectID(ot, oid);

		if(!(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT)) continue;

		team_won[(*obj)->GetOwner()] = true;
	}

	//update users
	for(vector<p_info>::iterator i=player_info.begin(); i!=player_info.end(); i++)
		if(i->logged_in && i->team != NULL_TEAM)
		{
			string err_msg;

			i->total_games++;

			if(!zmysql.IncreaseUserVariable(err_msg, i->db_id, "total_games", 1))
				printf("mysql error: %s\n", err_msg.c_str());

			if(team_won[i->team])
			{
				if(!zmysql.IncreaseUserVariable(err_msg, i->db_id, "wins", 1))
					printf("mysql error: %s\n", err_msg.c_str());
			}
			else
			{
				if(!zmysql.IncreaseUserVariable(err_msg, i->db_id, "loses", 1))
					printf("mysql error: %s\n", err_msg.c_str());
			}
		}

	//send out updates
	for(int i=0;i<player_info.size();i++)
		RelayLPlayerLoginInfo(i);
}

void ZServer::InitOnlineHistory()
{
	if(!psettings.use_mysql) return;

	next_online_history_time = current_time() + (60 * 15);
	next_online_history_player_count = 0;
	next_online_history_tray_player_count = 0;
}

void ZServer::CheckUpdateOnlineHistory()
{
	double the_time = current_time();

	if(!psettings.use_mysql) return;

	if(the_time >= next_online_history_time)
	{
		string err_msg;

		//last double check
		CheckOnlineHistoryPlayerCount();
		CheckOnlineHistoryTrayPlayerCount();

		//insert
		if(!zmysql.InsertOnlineHistoryEntry(err_msg, time(0), next_online_history_player_count, next_online_history_tray_player_count))
			printf("mysql error: %s\n", err_msg.c_str());

		//clear
		next_online_history_time = the_time + (60 * 15);
		next_online_history_player_count = 0;
		next_online_history_tray_player_count = 0;
	}
}

void ZServer::CheckOnlineHistoryPlayerCount()
{
	if(!psettings.use_mysql) return;

	int current_player_count = 0;

	//get
	if(psettings.require_login)
	{
		for(vector<p_info>::iterator i=player_info.begin(); i!=player_info.end();i++)
			if(i->logged_in)
				current_player_count++;
	}
	else
	{
		for(vector<p_info>::iterator i=player_info.begin(); i!=player_info.end();i++)
			if(i->mode == PLAYER_MODE)
				current_player_count++;
	}

	//set
	if(current_player_count > next_online_history_player_count)
		next_online_history_player_count = current_player_count;
}

void ZServer::CheckOnlineHistoryTrayPlayerCount()
{
	if(!psettings.use_mysql) return;

	int current_player_count = 0;

	for(vector<p_info>::iterator i=player_info.begin(); i!=player_info.end();i++)
		if(i->mode == TRAY_MODE)
			current_player_count++;

	//set
	if(current_player_count > next_online_history_tray_player_count)
		next_online_history_tray_player_count = current_player_count;
}

void ZServer::AwardAffiliateCreation(string ip)
{
	string err_msg;
	int users_found;

	if(!zmysql.IPInUserTable(err_msg, ip, users_found))
	{
		printf("mysql error: %s\n", err_msg.c_str());
		return;
	}

	//only award if this is the first creation with this ip
	if(users_found == 1)
	{
		int aff_id;
		bool ip_found;

		if(!zmysql.GetAffiliateId(err_msg, ip, aff_id, ip_found))
		{
			printf("mysql error: %s\n", err_msg.c_str());
			return;
		}

		//the ip is in the affiliate table
		//and it was brought in bought another user
		if(ip_found && aff_id != -1)
		{
			//reward the user
			if(!zmysql.IncreaseUserVariable(err_msg, aff_id, "aff_creates", 1))
				printf("mysql error: %s\n", err_msg.c_str());
		}
	}
}

void ZServer::PauseGame()
{
	if(ztime.IsPaused()) return;

	ztime.Pause();

	RelayGamePaused();
}

void ZServer::ResumeGame()
{
	if(!ztime.IsPaused()) return;

	ztime.Resume();

	RelayGamePaused();
}

void ZServer::RelayObjectGrenadeAmount(ZObject *obj, int player)
{
	obj_grenade_amount_packet packet; //RelayObjectGrenadeAmount

	if(!obj->CanHaveGrenades()) return;

	packet.ref_id = obj->GetRefID();
	packet.grenade_amount = obj->GetGrenadeAmount();

	if(player == -1)
		server_socket.SendMessageAll(SET_GRENADE_AMOUNT, (const char*)&packet, sizeof(obj_grenade_amount_packet));
	else
		server_socket.SendMessage(player, SET_GRENADE_AMOUNT, (const char*)&packet, sizeof(obj_grenade_amount_packet));
}

void ZServer::RelayPortraitAnim(int ref_id, int anim_id)
{
	do_portrait_anim_packet the_data;

	the_data.ref_id = ref_id;
	the_data.anim_id = anim_id;

	server_socket.SendMessageAll(DO_PORTRAIT_ANIM, (const char*)&the_data, sizeof(do_portrait_anim_packet));
}

void ZServer::RelayTeamEnded(int team, bool won)
{
	team_ended_packet the_data;

	the_data.team = team;
	the_data.won = won;

	server_socket.SendMessageAll(TEAM_ENDED, (const char*)&the_data, sizeof(team_ended_packet));
}

void ZServer::RelayGamePaused(int player)
{
	update_game_paused_packet packet;

	packet.game_paused = ztime.IsPaused();

	if(player == -1)
		server_socket.SendMessageAll(UPDATE_GAME_PAUSED, (const char*)&packet, sizeof(update_game_paused_packet));
	else
		server_socket.SendMessage(player, UPDATE_GAME_PAUSED, (const char*)&packet, sizeof(update_game_paused_packet));
}

void ZServer::RelayGameSpeed(int player)
{
	float_packet packet;

	packet.game_speed = ztime.GameSpeed();

	if(player == -1)
		server_socket.SendMessageAll(UPDATE_GAME_SPEED, (const char*)&packet, sizeof(float_packet));
	else
		server_socket.SendMessage(player, UPDATE_GAME_SPEED, (const char*)&packet, sizeof(float_packet));
}

bool ZServer::VoteRequired()
{
	int player_count = 0;

	for(vector<p_info>::iterator i=player_info.begin(); i!=player_info.end();i++)
			if(i->mode == PLAYER_MODE)
			{
				player_count++;

				if(player_count >= 2)
					return true;
			}

	return false;
}

bool ZServer::StartVote(int vote_type, int value, int player)
{
	if(vote_type < 0) return false;
	if(vote_type >= MAX_VOTE_TYPES) return false;

	//other restrictions
	switch(vote_type)
	{
	case CHANGE_MAP_VOTE:
		if(value < 0 || value >= selectable_map_list.size())
		{
			if(player != -1) SendNews(player, "invalid map choice, please type /listmaps", 0, 0, 0);
			return false;
		}
		break;
	case START_BOT:
	case STOP_BOT:
		if(value < 0) return false;
		if(value >= MAX_TEAM_TYPES) return false;
		if(value == NULL_TEAM) return false;
		break;
	case CHANGE_GAME_SPEED:
		if(!psettings.allow_game_speed_change)
		{
			if(player != -1) SendNews(player, "changing the game speed is not allowed on this server", 0, 0, 0);
			return false;
		}
		if(!value || value < 0)
		{
			if(player != -1) SendNews(player, "new game speed must be above zero", 0, 0, 0);
			return false;
		}
		break;
	}

	if(player != -1 && !CanVote(player))
	{
		SendNews(player, "you must be logged in to start a vote, please type /help", 0, 0, 0);
		return false;
	}

	if(zvote.VoteInProgress())
	{
		//it the same vote?
		if(vote_type == zvote.GetVoteType() && value == zvote.GetVoteValue())
			VoteYes(player);

		return false;
	}

	//if(!VoteRequired() || (player != -1 && player_info[player].voting_power >= VotesNeeded()))
	if(!VoteRequired() || (player != -1 && player_info[player].real_voting_power() >= VotesNeeded()))
	{
		ProcessVote(vote_type, value);
		return false;
	}

	if(zvote.StartVote(vote_type, value))
	{
		if(player != -1)
		{
			char message[500];
			string append_description;

			append_description = VoteAppendDescription();

			if(append_description.length())
				sprintf(message, "vote started by %s to %s: %s", player_info[player].name.c_str(), vote_type_string[vote_type].c_str(), append_description.c_str());
			else
				sprintf(message, "vote started by %s to %s", player_info[player].name.c_str(), vote_type_string[vote_type].c_str());

			//switch(vote_type)
			//{
			//case CHANGE_MAP_VOTE:
			//	sprintf(message, "vote started by %s to %s: %d. %s", player_info[player].name.c_str(), vote_type_string[vote_type].c_str(), value, selectable_map_list[value].c_str());
			//	break;
			//default:
			//	sprintf(message, "vote started by %s to %s", player_info[player].name.c_str(), vote_type_string[vote_type].c_str());
			//	break;
			//}

			BroadCastNews(message, 0, 0, 0);
		}

		ClearPlayerVotes();

		VoteYes(player);

		RelayVoteInfo();
		return true;
	}
	else
	{
		return false;
	}
}

bool ZServer::VoteYes(int player)
{
	if(!zvote.VoteInProgress()) return false;

	if(player_info[player].vote_choice != P_NULL_VOTE)
	{
		SendNews(player, "you have already voted", 0, 0, 0);
		return false;
	}

	if(!CanVote(player))
	{
		SendNews(player, "you must be logged in to vote, please type /help", 0, 0, 0);
		return false;
	}

	player_info[player].vote_choice = P_YES_VOTE;

	RelayLPlayerVoteChoice(player);

	CheckVote();

	SendNews(player, "you have voted yes", 0, 0, 0);

	return true;
}

bool ZServer::VoteNo(int player)
{
	if(!zvote.VoteInProgress()) return false;

	if(player_info[player].vote_choice != P_NULL_VOTE)
	{
		SendNews(player, "you have already voted", 0, 0, 0);
		return false;
	}

	if(!CanVote(player))
	{
		SendNews(player, "you must be logged in to vote, please type /help", 0, 0, 0);
		return false;
	}

	player_info[player].vote_choice = P_NO_VOTE;

	RelayLPlayerVoteChoice(player);

	CheckVote();

	SendNews(player, "you have voted no", 0, 0, 0);

	return true;
}

bool ZServer::VotePass(int player)
{
	if(!zvote.VoteInProgress()) return false;

	if(player_info[player].vote_choice != P_NULL_VOTE)
	{
		SendNews(player, "you have already voted", 0, 0, 0);
		return false;
	}

	if(!CanVote(player))
	{
		SendNews(player, "you must be logged in to vote, please type /help", 0, 0, 0);
		return false;
	}

	player_info[player].vote_choice = P_PASS_VOTE;

	RelayLPlayerVoteChoice(player);

	CheckVote();

	SendNews(player, "you have passed on voting", 0, 0, 0);

	return true;
}

void ZServer::CheckVoteExpired()
{
	if(!zvote.VoteInProgress()) return;

	if(zvote.TimeExpired())
	{
		KillVote();
		BroadCastNews("vote has expired", 0, 0, 0);
	}
}

void ZServer::KillVote()
{
	if(!zvote.VoteInProgress()) return;

	ClearPlayerVotes();
	zvote.ResetVote();
	RelayVoteInfo();
}

void ZServer::CheckVote()
{
	if(!zvote.VoteInProgress()) return;

	int votes_needed = VotesNeeded();

	if(VotesFor() >= votes_needed)
	{
		//process vote
		ProcessVote(zvote.GetVoteType(), zvote.GetVoteValue());

		//clean up
		KillVote();
	}
	else if(VotesAgainst() >= votes_needed)
	{
		KillVote();
	}
}

void ZServer::ProcessVote(int vote_type, int value)
{
	switch(vote_type)
	{
	case PAUSE_VOTE:
		PauseGame();
		break;
	case RESUME_VOTE:
		ResumeGame();
		break;
	case CHANGE_MAP_VOTE:
		if(value < 0) break;
		if(value >= selectable_map_list.size()) break;

		DoResetGame(selectable_map_list[value]);
		break;
	case START_BOT:
		if(!bot_thread[value]) StartBot(value);
		SetTeamsBotsIgnored(value, false);
		break;
	case STOP_BOT:
		SetTeamsBotsIgnored(value, true);
		break;
	case RESET_GAME_VOTE:
		DoResetGame(map_name);
		break;
	case RESHUFFLE_TEAMS_VOTE:
		ReshuffleTeams();
		break;
	case CHANGE_GAME_SPEED:
		if(value <= 0) break;
		ChangeGameSpeed(value / 100.0);
		break;
	}
}

bool ZServer::CanVote(int player)
{
	if(psettings.require_login && !player_info[player].logged_in) return false;

	return true;
}

void ZServer::RelayVoteInfo(int player)
{
	vote_info_packet packet;

	packet.in_progress = zvote.VoteInProgress();
	packet.vote_type = zvote.GetVoteType();
	packet.value = zvote.GetVoteValue();

	if(player == -1)
		server_socket.SendMessageAll(VOTE_INFO, (const char*)&packet, sizeof(vote_info_packet));
	else
		server_socket.SendMessage(player, VOTE_INFO, (const char*)&packet, sizeof(vote_info_packet));
}

void ZServer::ClearPlayerVotes()
{
	for(int i=0; i<player_info.size(); i++)
	{
		player_info[i].vote_choice = P_NULL_VOTE;

		RelayLPlayerVoteChoice(i);
	}
}

void ZServer::GivePlayerID(int player)
{
	player_id_packet packet;

	packet.p_id = player_info[player].p_id;

	server_socket.SendMessage(player, GIVE_PLAYER_ID, (const char*)&packet, sizeof(player_id_packet));
}

// the menu shows whatever string we send here. selectable_map_list holds the
// loadable PATHS (used to load the map by index), so we can't relabel those -
// instead read each map's embedded name (map_name, 50 bytes at header offset 4)
// and send THAT for display. Falls back to the bare filename when a map carries
// no useful name (custom/random maps), so nothing ever shows a worse label than
// before. (Names must not contain ',' - the wire format is comma-separated -
// which the campaign names don't.)
static string MapDisplayNameForList(const string &path)
{
	string name;

	FILE *fp = fopen(path.c_str(), "rb");
	if(fp)
	{
		char hdr[54];
		if(fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr))
		{
			hdr[53] = 0;          //map_name occupies bytes 4..53, null-padded
			name = string(hdr + 4);
		}
		fclose(fp);
	}

	//no real embedded name -> show the bare filename (no folder, no .map)
	if(name.empty() || name == "clone_map")
	{
		size_t s = path.find_last_of("/\\");
		name = (s == string::npos) ? path : path.substr(s + 1);
		if(name.size() > 4 && name.compare(name.size() - 4, 4, ".map") == 0)
			name.erase(name.size() - 4);
	}

	//never let a stray comma corrupt the comma-separated wire list
	for(size_t k = 0; k < name.size(); k++) if(name[k] == ',') name[k] = ' ';

	return name;
}

void ZServer::GivePlayerSelectableMapList(int player)
{
	string send_str;

	//populate send_str with the display name of each map (see helper above)
	for(vector<string>::iterator i=selectable_map_list.begin(); i!=selectable_map_list.end(); i++)
	{
		string disp = MapDisplayNameForList(*i);

		if(!send_str.length())
			send_str += disp;
		else
			send_str += "," + disp;
	}

	//send
	if(send_str.length())
		server_socket.SendMessage(player, GIVE_SELECTABLE_MAP_LIST, send_str.c_str(), send_str.length()+1);
	else
		server_socket.SendMessage(player, GIVE_SELECTABLE_MAP_LIST, NULL, 0);

	//#77: in a campaign the list IS the campaign sequence (set in Setup), so the
	//client can mark every entry past this index as locked. Skirmish/random don't
	//send it - the client defaults to "nothing locked".
	if(map_list.size() && !load_maps_randomly)
	{
		int val = max_unlocked_i;
		server_socket.SendMessage(player, GIVE_CAMPAIGN_UNLOCK, (char*)&val, sizeof(int));
	}
}

bool ZServer::TeamHasBot(int team, bool active_only)
{
	for(vector<p_info>::iterator i=player_info.begin(); i!=player_info.end();i++)
		if(i->team == team && i->mode == BOT_MODE)
		{
			if(active_only && !i->ignored)
				return true;
			else if(!active_only)
				return true;
		}

	return false;
}

void ZServer::SetTeamsBotsIgnored(int team, bool ignored)
{
	bool change_happened = false;

	if(team < 0) return;
	if(team >= MAX_TEAM_TYPES) return;

	for(int i=0; i<player_info.size();i++)
	{
		p_info &p = player_info[i];

		if(p.team == team && p.mode == BOT_MODE && p.ignored != ignored)
		{
			player_info[i].ignored = ignored;
			RelayLPlayerIgnored(i);

			change_happened = true;
		}
	}

	if(change_happened)
	{
		string send_str;

		if(ignored)
			send_str = "the " + team_type_string[team] + " team bot has been stopped";
		else
			send_str = "the " + team_type_string[team] + " team bot has been started";

		BroadCastNews(send_str.c_str());
	}
}

void ZServer::AttemptPlayerLogin(int player, string loginname, string password)
{
	//we using a database?
	if(!psettings.use_database)
	{
		SendNews(player, "login error: no database used", 0, 0, 0);
		return;
	}

	//player already logged in?
	if(player_info[player].logged_in)
	{
		SendNews(player, "login error: please log off first", 0, 0, 0);
		return;
	}

	if(!good_user_string(loginname.c_str()) || !good_user_string(password.c_str()))
	{
		char message[500];

		sprintf(message, "login error: only alphanumeric characters and entries under %d characters long allowed", MAX_PLAYER_NAME_SIZE);
		SendNews(player, message, 0, 0, 0);

		return;
	}

	//if using mysql, then attempt to log in
	if(psettings.use_mysql)
	{
		ZMysqlUser user;
		string err_msg;

		bool user_found;
		if(!zmysql.LoginUser(err_msg, loginname, password, user, user_found))
		{
			printf("mysql error: %s\n", err_msg.c_str());

			SendNews(player, "login error: error with the user database", 0, 0, 0);
		}
		else
		{
			if(user_found)
			{
				user.debug();

				LoginPlayer(player, user);
			}
			else
			{
				SendNews(player, "login error: invalid login details", 0, 0, 0);
			}
		}
	}
}

void ZServer::AttemptCreateUser(int player, string username, string loginname, string password, string email)
{
	if(!username.length() || !loginname.length() || !password.length() || !email.length())
	{
		SendNews(player, "create user error: all entries must be filled", 0, 0, 0);
		return;
	}

	if(!psettings.use_database)
	{
		SendNews(player, "create user error: no database used", 0, 0, 0);
		return;
	}

	//player already logged in?
	if(player_info[player].logged_in)
	{
		SendNews(player, "create user error: please log off first", 0, 0, 0);
		return;
	}

	if(psettings.use_mysql)
	{
		ZMysqlUser user;
		string err_msg;

		user.username = username;
		user.loginname = loginname;
		user.password = password;
		user.email = email;

		user.creation_time = time(0);
		user.creation_ip = player_info[player].ip;

		if(!user.format_okay())
		{
			char message[500];

			sprintf(message, "create user error: only alphanumeric characters and entries under %d characters long allowed", MAX_PLAYER_NAME_SIZE);
			SendNews(player, message, 0, 0, 0);

			return;
		}

		bool user_exists;
		if(!zmysql.CheckUserExistance(err_msg, user, user_exists))
		{
			printf("mysql error: %s\n", err_msg.c_str());

			SendNews(player, "create user error: error with the user database", 0, 0, 0);
		}
		else
		{
			if(user_exists)
			{
				SendNews(player, "create user error: user already exists", 0, 0, 0);
			}
			else
			{
				bool user_added;

				if(!zmysql.AddUser(err_msg, user, user_added))
				{
					printf("mysql error: %s\n", err_msg.c_str());

					SendNews(player, "create user error: error with the user database", 0, 0, 0);
				}
				else
				{
					if(user_added)
					{
						AwardAffiliateCreation(user.creation_ip);

						SendNews(player, string("user " + user.username + " created").c_str(), 0, 0, 0);

						//log them in
						AttemptPlayerLogin(player, loginname, password);
					}
					else
						SendNews(player, "create user error: unknown error", 0, 0, 0);
				}
			}
		}
	}
}

void ZServer::SendPlayerLoginRequired(int player)
{
	loginoff_packet packet;

	if(!psettings.require_login)
		packet.show_login = false;
	else
		packet.show_login = !player_info[player].logged_in;

	server_socket.SendMessage(player, GIVE_LOGINOFF, (const char*)&packet, sizeof(loginoff_packet));
}

void ZServer::MakeAllFortTurretsUnEjectable()
{
	for(vector<ZObject*>::iterator i=object_list.begin();i!=object_list.end();i++)
	{
		unsigned char ot, oid;

		(*i)->GetObjectID(ot, oid);

		if(ot != CANNON_OBJECT) continue;

		int x, y;

		(*i)->GetCords(x, y);

		if(AreaIsFortTurret(x / 16, y / 16)) (*i)->SetEjectableCannon(false);
	}
}

bool ZServer::ChangePlayerTeam(int player, int team)
{
	string send_str;

	if(team < 0) return false;
	if(team >= MAX_TEAM_TYPES) return false;

	player_info[player].team = (team_type)team;

	//update player lists
	RelayLPlayerTeam(player);

	int_packet packet;

	packet.team = team;

	server_socket.SendMessage(player, SET_TEAM, (const char*)&packet, sizeof(int_packet));

	send_str = "you have been set to the " + team_type_string[player_info[player].team] + " team";
	SendNews(player, send_str.c_str(), 0, 0, 0);

	return true;
}

void ZServer::ReshuffleTeams()
{
	vector<int> loggedin_to_be_changed;
	vector<int> players_to_be_changed;
	vector<int> teams_available;
	vector<int> orig_teams_available;

	//collect players that need changed
	for(int i=0; i<player_info.size(); i++)
		if(player_info[i].mode == PLAYER_MODE)
	{
		if(player_info[i].logged_in)
			loggedin_to_be_changed.push_back(i);
		else
			players_to_be_changed.push_back(i);
	}

	//collect available teams
	{
		bool team_found[MAX_TEAM_TYPES];

		//clear
		for(int i=0;i<MAX_TEAM_TYPES;i++)
			team_found[i] = false;

		//populate team_won[]
		for(vector<ZObject*>::iterator obj=object_list.begin(); obj!=object_list.end(); obj++)
		{
			unsigned char ot, oid;
			
			(*obj)->GetObjectID(ot, oid);

			if(!(ot == ROBOT_OBJECT || ot == VEHICLE_OBJECT || ot == CANNON_OBJECT)) continue;

			team_found[(*obj)->GetOwner()] = true;
		}

		for(int i=RED_TEAM;i<MAX_TEAM_TYPES;i++)
			if(team_found[i] && !TeamHasBot(i, true))
				teams_available.push_back(i);
	}

	if(!loggedin_to_be_changed.size() && !players_to_be_changed.size())
	{
		BroadCastNews("reshuffle teams error: no players to shuffle");
		return;
	}

	if(!teams_available.size())
	{
		BroadCastNews("reshuffle teams error: no available teams to shuffle to");
		return;
	}

	//set this
	orig_teams_available = teams_available;

	//logged in players first
	for(vector<int>::iterator i=loggedin_to_be_changed.begin(); i!=loggedin_to_be_changed.end(); i++)
	{
		player_info[*i].team = NULL_TEAM;

		if(!teams_available.size()) teams_available = orig_teams_available;
		if(!teams_available.size()) return;

		int random_c;

		random_c = rand() % teams_available.size();

		ChangePlayerTeam(*i, teams_available[random_c]);

		teams_available.erase(teams_available.begin() + random_c);
	}

	//other players
	for(vector<int>::iterator i=players_to_be_changed.begin(); i!=players_to_be_changed.end(); i++)
	{
		player_info[*i].team = NULL_TEAM;

		if(!teams_available.size()) teams_available = orig_teams_available;
		if(!teams_available.size()) return;

		int random_c;

		random_c = rand() % teams_available.size();

		ChangePlayerTeam(*i, teams_available[random_c]);

		teams_available.erase(teams_available.begin() + random_c);
	}

	BroadCastNews("the teams have been reshuffled");
}

void ZServer::CheckPlayerSuggestions()
{
	double the_time = current_time();

	if(the_time >= next_make_suggestions_time)
	{
		next_make_suggestions_time = the_time + 30;

		SuggestReshuffleTeams();
	}
}

bool ZServer::SuggestReshuffleTeams()
{
	int players_on_team[MAX_TEAM_TYPES];
	int bots_on_team[MAX_TEAM_TYPES];
	int only_player_team = -1;

	//clear
	for(int i=0;i<MAX_TEAM_TYPES;i++)
	{
		players_on_team[i] = 0;
		bots_on_team[i] = 0;
	}

	for(int i=0; i<player_info.size(); i++)
	{
		if(player_info[i].ignored) continue;

		switch(player_info[i].mode)
		{
			case PLAYER_MODE:
				if(psettings.require_login && player_info[i].logged_in)
					players_on_team[player_info[i].team]++;
				else if(!psettings.require_login)
					players_on_team[player_info[i].team]++;
				break;
			case BOT_MODE:
				bots_on_team[player_info[i].team]++;
				break;
			default:
				break;
		}
	}

	//find the only player team
	for(int i=RED_TEAM;i<MAX_TEAM_TYPES;i++)
		if(players_on_team[i])
		{
			if(only_player_team == -1)
				only_player_team = i;
			else
				return false;
		}

	//any players on a team?
	if(only_player_team == -1) return false;

	//any bots on other teams?
	for(int i=RED_TEAM;i<MAX_TEAM_TYPES;i++)
		if(bots_on_team[i] && i != only_player_team)
			return false;

	//ok we need to suggest either to reshuffle or turn on bots
	if(players_on_team[only_player_team] > 1)
		BroadCastNews("please type in /help to learn about the commands /changeteam, /reshuffleteams, and /startbot");
	else
		BroadCastNews("please type in /help to learn about the command /startbot");

	return true;
}

void ZServer::ChangeGameSpeed(float new_speed)
{
	char send_str[1500];

	//set
	ztime.SetGameSpeed(new_speed);

	//#73: remember the speed across sessions (applied again at startup) - but NOT on
	//a hosted server (#247): persisting one match's speed leaks it into the next
	//match (and every client) on a reused dedicated server.
	zod_game_speed = ztime.GameSpeed();
	if(!allow_remote_clients) ZPrefs_Save();

	ZDiag("ChangeGameSpeed: now %d%% (hosted=%d)", (int)(ztime.GameSpeed() * 100), (int)allow_remote_clients);

	//tell them all the news
	RelayGameSpeed();

	sprintf(send_str, "game speed changed to %d%%", (int)(ztime.GameSpeed() * 100));
	BroadCastNews(send_str);
}
