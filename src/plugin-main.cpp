/*
Camerist - camera control for OBS Studio
Copyright (C) 2026 tomi_tomeh

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include "app.hpp"
#include "browser-panel.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <QEvent>
#include <QLabel>
#include <QMainWindow>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return obs_module_text("Description");
}

App &app()
{
	static App instance;
	return instance;
}

/* ---------------------------------------------------------------------- */
/* Actions                                                                 */
/* ---------------------------------------------------------------------- */
static double Dur(double d)
{
	return d < 0 ? app().store.MoveDuration() : d;
}

static std::mutex lastPresetMutex;
static std::string lastPresetId; // dernière position appelée, pour suivante / précédente

double PresetDuration(const QJsonObject &preset)
{
	QJsonValue d = preset.value("duration");
	return d.isDouble() && d.toDouble() >= 0 ? d.toDouble() : app().store.MoveDuration();
}

void GoPresetObject(const QJsonObject &p, double duration)
{
	std::map<int, double> target;
	for (int a = 0; a < AXIS_COUNT; a++)
		if (p.contains(AXIS_NAMES[a]))
			target[a] = p.value(AXIS_NAMES[a]).toDouble();
	app().cam.GoTo(target, duration < 0 ? PresetDuration(p) : duration);
	std::lock_guard<std::mutex> lock(lastPresetMutex);
	lastPresetId = p.value("id").toString().toStdString();
}

QJsonObject GoPreset(const std::string &key, double duration)
{
	QJsonObject p = app().store.FindPreset(key);
	if (p.isEmpty())
		throw std::runtime_error(Text("Error.PresetNotFound"));
	GoPresetObject(p, duration);
	return p;
}

QJsonObject GoNext(int direction)
{
	QJsonArray list = app().store.Presets();
	int n = list.size();
	if (n == 0)
		throw std::runtime_error(Text("Error.PresetNotFound"));
	std::string last;
	{
		std::lock_guard<std::mutex> lock(lastPresetMutex);
		last = lastPresetId;
	}
	int index = -1;
	for (int i = 0; i < n; i++)
		if (list[i].toObject().value("id").toString().toStdString() == last)
			index = i;
	int next = index < 0 ? (direction > 0 ? 0 : n - 1) : ((index + direction) % n + n) % n;
	QJsonObject p = list[next].toObject();
	GoPresetObject(p, -1);
	return p;
}

void DoHome(double duration)
{
	app().cam.Home(Dur(duration));
}

void DoFlip(double duration)
{
	CameraStatus s = app().cam.Status();
	if (!s.has[AXIS_PAN])
		throw std::runtime_error(Text("Error.NotControllable"));
	double front = (double)s.ranges[AXIS_PAN].def;
	/* si on regarde plutôt devant, on passe derrière, sinon on revient devant */
	double target = s.pos[AXIS_PAN] < front + 90 ? front + 180 : front;
	app().cam.GoTo({{AXIS_PAN, target}}, Dur(duration));
}

void DoZoom(int direction)
{
	CameraStatus s = app().cam.Status();
	if (!s.has[AXIS_ZOOM])
		throw std::runtime_error(Text("Error.NotControllable"));
	double step = app().store.Get().value("zoom_step").toDouble(25);
	app().cam.GoTo({{AXIS_ZOOM, s.pos[AXIS_ZOOM] + direction * step}}, std::min(0.6, app().store.MoveDuration()));
}

/* ---------------------------------------------------------------------- */
/* Raccourcis clavier, enregistrés dans Paramètres > Raccourcis d'OBS      */
/* ---------------------------------------------------------------------- */
static std::map<std::string, obs_hotkey_id> hotkeys; // "home", "preset:<id>"…
static std::mutex hotkeyMutex;
static obs_data_t *hotkeyData = nullptr; // combinaisons enregistrées

static std::string HotkeysPath()
{
	char *p = obs_module_config_path("hotkeys.json");
	std::string s = p ? p : "";
	bfree(p);
	return s;
}

static void RunSafe(const std::function<void()> &fn)
{
	try {
		fn();
	} catch (const std::exception &e) {
		obs_log(LOG_WARNING, "hotkey: %s", e.what());
	}
}

static void HotkeyPressed(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	std::string key = static_cast<const char *>(data);
	/* on ne bloque pas le thread des raccourcis d'OBS */
	std::thread([key]() {
		RunSafe([&]() {
			/* une ronde se lance ou s'arrête ; toute autre commande arrête la ronde */
			if (key.rfind("tour:", 0) == 0) {
				TourToggle(key.substr(5));
				return;
			}
			TourStop();
			if (key == "home")
				DoHome();
			else if (key == "flip")
				DoFlip();
			else if (key == "zoom_in")
				DoZoom(1);
			else if (key == "zoom_out")
				DoZoom(-1);
			else if (key == "next")
				GoNext(1);
			else if (key == "prev")
				GoNext(-1);
			else if (key.rfind("preset:", 0) == 0)
				GoPreset(key.substr(7));
		});
	}).detach();
}

/* Les chaînes passées en `data` doivent vivre aussi longtemps que le raccourci. */
static std::map<std::string, std::unique_ptr<std::string>> hotkeyKeys;

static void RegisterHotkey(const std::string &key, const std::string &description)
{
	auto it = hotkeys.find(key);
	if (it != hotkeys.end()) {
		obs_hotkey_set_description(it->second, description.c_str());
		return;
	}
	hotkeyKeys[key] = std::make_unique<std::string>(key);
	std::string name = "camerist." + key;
	std::replace(name.begin(), name.end(), ':', '.');
	obs_hotkey_id id = obs_hotkey_register_frontend(name.c_str(), description.c_str(), HotkeyPressed,
							(void *)hotkeyKeys[key]->c_str());
	hotkeys[key] = id;
	if (hotkeyData) {
		obs_data_array_t *arr = obs_data_get_array(hotkeyData, name.c_str());
		if (arr) {
			obs_hotkey_load(id, arr);
			obs_data_array_release(arr);
		}
	}
}

static void RegisterFixedHotkeys()
{
	std::lock_guard<std::mutex> lock(hotkeyMutex);
	RegisterHotkey("home", Text("Hotkey.Home"));
	RegisterHotkey("flip", Text("Hotkey.Flip"));
	RegisterHotkey("zoom_in", Text("Hotkey.ZoomIn"));
	RegisterHotkey("zoom_out", Text("Hotkey.ZoomOut"));
	RegisterHotkey("next", Text("Hotkey.Next"));
	RegisterHotkey("prev", Text("Hotkey.Prev"));
	RegisterHotkey("tour_stop", Text("Hotkey.TourStop"));
}

void SyncPresetHotkeys()
{
	std::lock_guard<std::mutex> lock(hotkeyMutex);
	QJsonArray presets = app().store.Presets();
	std::map<std::string, bool> keep;
	for (int i = 0; i < presets.size(); i++) {
		QJsonObject p = presets[i].toObject();
		std::string key = "preset:" + p.value("id").toString().toStdString();
		std::string desc = Text("Hotkey.Preset") + " " + std::to_string(i + 1) + " : " +
				   p.value("name").toString().toStdString();
		RegisterHotkey(key, desc);
		keep[key] = true;
	}
	QJsonArray tours = app().store.Tours();
	for (int i = 0; i < tours.size(); i++) {
		QJsonObject t = tours[i].toObject();
		std::string key = "tour:" + t.value("id").toString().toStdString();
		std::string desc = Text("Hotkey.Tour") + " " + std::to_string(i + 1) + " : " +
				   t.value("name").toString().toStdString();
		RegisterHotkey(key, desc);
		keep[key] = true;
	}
	for (auto it = hotkeys.begin(); it != hotkeys.end();) {
		bool dynamic = it->first.rfind("preset:", 0) == 0 || it->first.rfind("tour:", 0) == 0;
		if (dynamic && !keep.count(it->first)) {
			obs_hotkey_unregister(it->second);
			hotkeyKeys.erase(it->first);
			it = hotkeys.erase(it);
		} else {
			++it;
		}
	}
}

void SaveHotkeys()
{
	std::lock_guard<std::mutex> lock(hotkeyMutex);
	if (!hotkeyData)
		hotkeyData = obs_data_create();
	for (auto &kv : hotkeys) {
		std::string name = "camerist." + kv.first;
		std::replace(name.begin(), name.end(), ':', '.');
		obs_data_array_t *arr = obs_hotkey_save(kv.second);
		obs_data_set_array(hotkeyData, name.c_str(), arr);
		obs_data_array_release(arr);
	}
	obs_data_save_json_safe(hotkeyData, HotkeysPath().c_str(), "tmp", "bak");
}

struct BindingSearch {
	obs_hotkey_id id;
	std::string text;
};

std::string HotkeyText(const std::string &key)
{
	obs_hotkey_id id;
	{
		std::lock_guard<std::mutex> lock(hotkeyMutex);
		auto it = hotkeys.find(key);
		if (it == hotkeys.end())
			return "";
		id = it->second;
	}
	BindingSearch search{id, ""};
	obs_enum_hotkey_bindings(
		[](void *data, size_t, obs_hotkey_binding_t *binding) {
			auto *s = static_cast<BindingSearch *>(data);
			if (obs_hotkey_binding_get_hotkey_id(binding) != s->id)
				return true;
			struct dstr str = {0};
			obs_key_combination_to_str(obs_hotkey_binding_get_key_combination(binding), &str);
			if (str.array && *str.array) {
				if (!s->text.empty())
					s->text += ", ";
				s->text += str.array;
			}
			dstr_free(&str);
			return true;
		},
		&search);
	return search.text;
}

bool SetHotkey(const std::string &key, const QJsonObject &combo)
{
	obs_hotkey_id id;
	{
		std::lock_guard<std::mutex> lock(hotkeyMutex);
		auto it = hotkeys.find(key);
		if (it == hotkeys.end())
			return false;
		id = it->second;
	}
	if (combo.isEmpty()) {
		obs_hotkey_load_bindings(id, nullptr, 0);
	} else {
		obs_key_combination_t c = {};
		c.key = obs_key_from_name(combo.value("key").toString().toUtf8().constData());
		if (c.key == OBS_KEY_NONE)
			return false;
		if (combo.value("shift").toBool())
			c.modifiers |= INTERACT_SHIFT_KEY;
		if (combo.value("ctrl").toBool())
			c.modifiers |= INTERACT_CONTROL_KEY;
		if (combo.value("alt").toBool())
			c.modifiers |= INTERACT_ALT_KEY;
		if (combo.value("meta").toBool())
			c.modifiers |= INTERACT_COMMAND_KEY;
		obs_hotkey_load_bindings(id, &c, 1);
	}
	SaveHotkeys();
	return true;
}

/* ---------------------------------------------------------------------- */
/* Dock dans OBS                                                           */
/* ---------------------------------------------------------------------- */
/* Quand on ferme le dock, OBS envoie un évènement « User + Close » à son contenu.
   Les docks navigateur d'OBS ferment alors la page web ; elle est recréée
   automatiquement à la réouverture. Sans ça, la page reste blanche. */
class DockCloseWatcher : public QObject {
public:
	explicit DockCloseWatcher(QCefWidget *widget) : QObject(widget), cef(widget) {}

protected:
	bool eventFilter(QObject *obj, QEvent *event) override
	{
		if (event->type() == QEvent::Type(QEvent::User + QEvent::Close) && obs_browser_qcef_version() >= 2)
			cef->closeBrowser();
		return QObject::eventFilter(obj, event);
	}

private:
	QCefWidget *cef;
};

static void CreateDock()
{
	if (!app().port)
		return;
	std::string url = "http://127.0.0.1:" + std::to_string(app().port) + "/";
	QWidget *content = nullptr;
	QCef *cef = obs_browser_init_panel();
	if (cef) {
		cef->init_browser();
		cef->wait_for_browser_init();
		QCefWidget *browser = cef->create_widget(nullptr, url);
		if (browser)
			browser->installEventFilter(new DockCloseWatcher(browser));
		content = browser;
	}
	if (!content) {
		/* obs-browser absent : on indique au moins l'adresse */
		auto *label = new QLabel(QString::fromStdString(Text("Dock.NoBrowser") + "\n" + url));
		label->setWordWrap(true);
		label->setTextInteractionFlags(Qt::TextSelectableByMouse);
		label->setMargin(12);
		content = label;
	}
	content->setMinimumSize(300, 300);
	if (!obs_frontend_add_dock_by_id("camerist", Text("Dock.Title").c_str(), content))
		obs_log(LOG_WARNING, "could not add the dock");
}

/* ---------------------------------------------------------------------- */
/* Évènements d'OBS                                                        */
/* ---------------------------------------------------------------------- */
/* Positions liées aux scènes.
   Le mouvement part pendant la transition (signal transition_start de la
   transition du programme) au lieu d'attendre la fin de
   la transition (SCENE_CHANGED). Réglage « scene_timing » :
     start : dès le début de la transition
     point : au point de transition (stinger : son réglage ; fondu vers une
             couleur : son point de bascule ; autres : moitié de la durée)
     end   : à la fin de la transition (ancien comportement)
   plus un décalage « scene_offset_ms » (peut être négatif).
   SCENE_CHANGED sert de repli (coupure sans transition, chargement d'une
   collection) et ne relance pas une scène déjà traitée au début de la
   transition. */
namespace {

using Clock = std::chrono::steady_clock;

std::mutex sceneMutex;
std::condition_variable sceneWake;
std::thread sceneWorker;
bool sceneQuit = false;
bool scenePending = false;
std::string sceneTarget;
Clock::time_point sceneDue;
std::map<std::string, Clock::time_point> sceneHandled; // scènes déjà traitées au début d'une transition
std::mutex transitionsMutex;
std::vector<obs_weak_source_t *> connectedTransitions; // transitions dont on écoute transition_start

std::string SceneTiming()
{
	std::string t = app().store.Get().value("scene_timing").toString("point").toStdString();
	return (t == "start" || t == "end") ? t : "point";
}

long long SceneOffsetMs()
{
	return (long long)app().store.Get().value("scene_offset_ms").toDouble(0);
}

void ApplySceneTarget(const std::string &target)
{
	/* une scène peut lancer une position ou une ronde ("tour:<id>") */
	RunSafe([&]() {
		if (target.rfind("tour:", 0) == 0) {
			TourStart(target.substr(5));
		} else {
			TourStop();
			GoPreset(target);
		}
	});
}

void SceneLoop()
{
	std::unique_lock<std::mutex> lock(sceneMutex);
	while (!sceneQuit) {
		if (!scenePending) {
			sceneWake.wait(lock);
			continue;
		}
		if (Clock::now() < sceneDue) {
			sceneWake.wait_until(lock, sceneDue);
			continue;
		}
		std::string target = sceneTarget;
		scenePending = false;
		lock.unlock();
		ApplySceneTarget(target);
		lock.lock();
	}
}

/* Une seule action en attente : un nouveau changement de scène remplace le précédent. */
void ScheduleScene(const std::string &target, long long delayMs)
{
	{
		std::lock_guard<std::mutex> lock(sceneMutex);
		sceneTarget = target;
		sceneDue = Clock::now() + std::chrono::milliseconds(std::max(0LL, delayMs));
		scenePending = true;
	}
	sceneWake.notify_all();
}

/* Délai entre le début de la transition et son point de transition, en ms. */
long long TransitionDurationMs(obs_source_t *transition, obs_source_t *scene)
{
	/* transition propre à la scène (« Remplacer la transition ») : sa durée est enregistrée dans la scène */
	obs_data_t *priv = obs_source_get_private_settings(scene);
	const char *over = obs_data_get_string(priv, "transition");
	long long duration = -1;
	if (over && *over && strcmp(over, obs_source_get_name(transition)) == 0) {
		obs_data_set_default_int(priv, "transition_duration", 300);
		duration = obs_data_get_int(priv, "transition_duration");
	}
	obs_data_release(priv);
	return duration >= 0 ? duration : obs_frontend_get_transition_duration();
}

long long TransitionPointMs(obs_source_t *transition, obs_source_t *scene)
{
	const char *id = obs_source_get_unversioned_id(transition);
	if (!id || strcmp(id, "cut_transition") == 0)
		return 0;
	long long duration = TransitionDurationMs(transition, scene);
	long long ms = duration / 2;
	obs_data_t *settings = obs_source_get_settings(transition);
	if (strcmp(id, "obs_stinger_transition") == 0) {
		long long point = obs_data_get_int(settings, "transition_point");
		if (obs_data_get_int(settings, "tp_type") == 1) { // point exprimé en images
			obs_video_info ovi;
			ms = (obs_get_video_info(&ovi) && ovi.fps_num)
				     ? point * 1000 * (long long)ovi.fps_den / (long long)ovi.fps_num
				     : 0;
		} else {
			ms = point;
		}
	} else if (strcmp(id, "fade_to_color_transition") == 0) {
		ms = duration * obs_data_get_int(settings, "switch_point") / 100;
	}
	obs_data_release(settings);
	return std::max(0LL, ms);
}

void OnTransitionStart(void *, calldata_t *cd)
{
	obs_source_t *transition = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
	if (!transition)
		return;
	/* seulement la transition du programme (pas l'aperçu du mode Studio ni une transition imbriquée) */
	obs_source_t *program = obs_get_output_source(0);
	bool isProgram = program == transition;
	obs_source_release(program);
	if (!isProgram)
		return;

	std::string timing = SceneTiming();
	if (timing == "end")
		return;

	obs_source_t *dest = obs_transition_get_source(transition, OBS_TRANSITION_SOURCE_B);
	if (!dest)
		return;
	std::string scene = obs_source_get_name(dest);

	std::string target = app().store.PresetForScene(scene);
	{
		std::lock_guard<std::mutex> lock(sceneMutex);
		if (!target.empty())
			sceneHandled[scene] = Clock::now();
		else
			scenePending = false; // scène sans position : on oublie un mouvement encore en attente
	}
	long long delay = target.empty() ? 0 : (timing == "start" ? 0 : TransitionPointMs(transition, dest)) + SceneOffsetMs();
	obs_source_release(dest);
	if (!target.empty())
		ScheduleScene(target, delay);
}

/* Les transitions d'OBS sont des sources privées : leurs signaux ne passent
   pas par le gestionnaire global de libobs. On se branche donc sur chaque
   transition de la liste (dont celles utilisées comme transition propre à une
   scène), et on refait les branchements quand la liste ou la collection change. */
void DisconnectTransitions()
{
	std::lock_guard<std::mutex> lock(transitionsMutex);
	for (obs_weak_source_t *weak : connectedTransitions) {
		obs_source_t *tr = obs_weak_source_get_source(weak);
		if (tr) {
			signal_handler_disconnect(obs_source_get_signal_handler(tr), "transition_start",
						  OnTransitionStart, nullptr);
			obs_source_release(tr);
		}
		obs_weak_source_release(weak);
	}
	connectedTransitions.clear();
}

void ConnectTransitions()
{
	DisconnectTransitions();
	std::vector<obs_source_t *> all;
	obs_frontend_source_list list = {};
	obs_frontend_get_transitions(&list);
	for (size_t i = 0; i < list.sources.num; i++)
		all.push_back(obs_source_get_ref(list.sources.array[i]));
	obs_frontend_source_list_free(&list);
	obs_source_t *current = obs_frontend_get_current_transition();
	if (current) {
		if (std::find(all.begin(), all.end(), current) == all.end())
			all.push_back(current);
		else
			obs_source_release(current);
	}

	std::lock_guard<std::mutex> lock(transitionsMutex);
	for (obs_source_t *tr : all) {
		if (!tr)
			continue;
		signal_handler_connect(obs_source_get_signal_handler(tr), "transition_start", OnTransitionStart, nullptr);
		connectedTransitions.push_back(obs_source_get_weak_source(tr));
		obs_source_release(tr);
	}
	obs_log(LOG_INFO, "listening to %zu scene transitions", connectedTransitions.size());
}

void StartSceneSync()
{
	sceneQuit = false;
	sceneWorker = std::thread(SceneLoop);
}

void StopSceneSync()
{
	DisconnectTransitions();
	{
		std::lock_guard<std::mutex> lock(sceneMutex);
		sceneQuit = true;
		scenePending = false;
	}
	sceneWake.notify_all();
	if (sceneWorker.joinable())
		sceneWorker.join();
}

} // namespace

static void OnSceneChanged()
{
	obs_source_t *scene = obs_frontend_get_current_scene();
	if (!scene)
		return;
	std::string name = obs_source_get_name(scene);
	obs_source_release(scene);
	{
		/* déjà lancé au début de la transition : on ne relance pas */
		std::lock_guard<std::mutex> lock(sceneMutex);
		auto it = sceneHandled.find(name);
		bool handled = it != sceneHandled.end() && Clock::now() - it->second < std::chrono::seconds(30);
		for (auto i = sceneHandled.begin(); i != sceneHandled.end();)
			i = (i->first == name || Clock::now() - i->second > std::chrono::seconds(30)) ? sceneHandled.erase(i)
												 : std::next(i);
		if (handled)
			return;
	}
	std::string target = app().store.PresetForScene(name);
	if (target.empty())
		return;
	ScheduleScene(target, SceneTiming() == "end" ? SceneOffsetMs() : 0);
}

static void OnFrontendEvent(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		CreateDock();
		ConnectTransitions();
		break;
	case OBS_FRONTEND_EVENT_TRANSITION_CHANGED:
	case OBS_FRONTEND_EVENT_TRANSITION_LIST_CHANGED:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		ConnectTransitions();
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
		DisconnectTransitions();
		break;
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
		OnSceneChanged();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		DisconnectTransitions();
		SaveHotkeys();
		break;
	default:
		break;
	}
}

/* ---------------------------------------------------------------------- */
/* Chargement du module                                                    */
/* ---------------------------------------------------------------------- */
bool obs_module_load(void)
{
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *cfgPath = obs_module_config_path("camerist.json");
	app().store.Load(cfgPath ? cfgPath : "");
	bfree(cfgPath);

	hotkeyData = obs_data_create_from_json_file_safe(HotkeysPath().c_str(), "bak");

	QJsonObject cfg = app().store.Get();
	QJsonObject js = cfg.value("jog_speed").toObject();
	for (int a = 0; a < AXIS_COUNT; a++)
		if (js.contains(AXIS_NAMES[a]))
			app().cam.SetJogSpeed(a, js.value(AXIS_NAMES[a]).toDouble());
	app().cam.Start(app().store.CameraName());

	StartServer(app().store.Port());

	RegisterFixedHotkeys();
	SyncPresetHotkeys();
	obs_frontend_add_event_callback(OnFrontendEvent, nullptr);
	StartSceneSync();

	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(OnFrontendEvent, nullptr);
	StopSceneSync();
	StopServer();
	TourStop();
	app().cam.Stop();
	if (hotkeyData) {
		obs_data_release(hotkeyData);
		hotkeyData = nullptr;
	}
	obs_log(LOG_INFO, "plugin unloaded");
}
