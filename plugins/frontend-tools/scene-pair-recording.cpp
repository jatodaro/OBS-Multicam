#include <obs-frontend-api.h>
#include <obs-module.h>
#include <obs.hpp>

#include <QAction>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDir>
#include <QFormLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTimer>

#include <array>
#include <atomic>
#include <memory>

namespace {
struct SceneFile {
	OBSView view;
	OBSEncoderAutoRelease h264;
	OBSEncoderAutoRelease aac;
	OBSOutputAutoRelease output;
	std::atomic_bool failed = false;

	static void stopped(void *data, calldata_t *params)
	{
		if (calldata_int(params, "code") != OBS_OUTPUT_SUCCESS)
			static_cast<SceneFile *>(data)->failed = true;
	}

	bool prepare(obs_source_t *scene, const QString &path)
	{
		view = obs_view_create();
		auto *video = obs_view_add(view);
		if (!video)
			return false;
		obs_view_set_source(view, 0, scene);

		OBSDataAutoRelease settings = obs_data_create();
		obs_data_set_string(settings, "rate_control", "CRF");
		obs_data_set_int(settings, "crf", 20);
		const char *name = obs_source_get_name(scene);
		h264 = obs_video_encoder_create("obs_x264", name, settings, nullptr);
		aac = obs_audio_encoder_create("ffmpeg_aac", name, nullptr, 0, nullptr);
		OBSDataAutoRelease file = obs_data_create();
		obs_data_set_string(file, "path", path.toUtf8().constData());
		output = obs_output_create("ffmpeg_muxer", name, file, nullptr);
		if (!output || !h264 || !aac)
			return false;
		obs_encoder_set_video(h264, video);
		obs_encoder_set_audio(aac, obs_get_audio());
		obs_output_set_video_encoder(output, h264);
		obs_output_set_audio_encoder(output, aac, 0);
		signal_handler_connect(obs_output_get_signal_handler(output), "stop", stopped, this);
		return true;
	}

	~SceneFile()
	{
		if (output)
			signal_handler_disconnect(obs_output_get_signal_handler(output), "stop", stopped, this);
		// Finish capture before removing the video mix.
		output = nullptr;
		h264 = nullptr;
		aac = nullptr;
		if (view)
			obs_view_remove(view);
	}
};

using SceneFiles = std::array<SceneFile, 2>;

class ScenePairDialog : public QDialog {
	std::array<QComboBox *, 2> selectors;
	QLabel *status;
	QPushButton *button;
	QTimer monitor;
	std::unique_ptr<SceneFiles> files;
	QString directory;
	bool stopping = false;
	bool interrupted = false;

	bool validSelection() const
	{
		return selectors[0]->currentIndex() >= 0 && selectors[1]->currentIndex() >= 0 &&
		       selectors[0]->currentData() != selectors[1]->currentData();
	}

	void start()
	{
		if (!validSelection())
			return;
		char *path = obs_frontend_get_current_record_output_path();
		QString base = QString::fromUtf8(path);
		bfree(path);
		if (base.isEmpty() || !QDir().mkpath(base)) {
			status->setText(obs_module_text("ScenePair.PathError"));
			return;
		}

		QString stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss");
		QTemporaryDir take(QDir(base).filePath("Multicam-" + stamp + "-XXXXXX"));
		if (!take.isValid()) {
			status->setText(obs_module_text("ScenePair.PathError"));
			return;
		}
		auto pair = std::make_unique<SceneFiles>();
		for (size_t i = 0; i < selectors.size(); ++i) {
			auto *selector = selectors[i];
			OBSSourceAutoRelease scene = obs_get_source_by_uuid(selector->currentData().toByteArray().constData());
			QString name = selector->currentText().left(48);
			name.replace(QRegularExpression(R"([\\/:*?"<>|\x00-\x1f])"), "_");
			QString filename = QString("%1 - %2.mkv").arg(i + 1).arg(name);
			if (!scene || obs_source_removed(scene) || !(*pair)[i].prepare(scene, take.filePath(filename))) {
				status->setText(QString::fromUtf8(obs_module_text("ScenePair.StartError")).arg(selector->currentText()));
				return;
			}
		}

		take.setAutoRemove(false);
		directory = take.path();
		for (size_t i = 0; i < pair->size(); ++i) {
			if (!obs_output_start((*pair)[i].output)) {
				pair.reset();
				QDir().rmdir(directory); // Only remove an empty take.
				status->setText(QString::fromUtf8(obs_module_text("ScenePair.StartError")).arg(selectors[i]->currentText()));
				return;
			}
		}
		files = std::move(pair);
		interrupted = false;
		stopping = false;
		for (auto *selector : selectors)
			selector->setEnabled(false);
		button->setText(obs_module_text("Stop"));
		status->setText(QString::fromUtf8(obs_module_text("ScenePair.Recording")).arg(directory));
		monitor.start();
	}

	void stop()
	{
		stopping = true;
		button->setEnabled(false);
		status->setText(obs_module_text("ScenePair.Stopping"));
		for (auto &file : *files)
			if (obs_output_active(file.output))
				obs_output_stop(file.output);
	}

	void checkOutputs()
	{
		bool anyActive = false;
		for (auto &file : *files) {
			bool active = obs_output_active(file.output);
			anyActive |= active;
			interrupted |= file.failed || (!active && !stopping);
		}
		if (interrupted && !stopping)
			stop();
		if (!anyActive)
			finish();
	}

public:
	explicit ScenePairDialog(QWidget *parent) : QDialog(parent)
	{
		setWindowTitle(obs_module_text("ScenePair"));
		auto *layout = new QFormLayout(this);
		layout->addRow(new QLabel(obs_module_text("ScenePair.Description")));
		selectors = {new QComboBox, new QComboBox};
		layout->addRow(obs_module_text("ScenePair.First"), selectors[0]);
		layout->addRow(obs_module_text("ScenePair.Second"), selectors[1]);
		status = new QLabel;
		status->setTextFormat(Qt::PlainText);
		status->setWordWrap(true);
		layout->addRow(status);
		button = new QPushButton(obs_module_text("Start"));
		layout->addRow(button);
		for (auto *selector : selectors)
			connect(selector, &QComboBox::currentIndexChanged, this, [this] {
				button->setEnabled(validSelection());
				button->setToolTip(validSelection() ? QString() : obs_module_text("ScenePair.DifferentScenes"));
			});
		connect(button, &QPushButton::clicked, this, [this] {
			if (files)
				stop();
			else
				start();
		});
		monitor.setInterval(200);
		connect(&monitor, &QTimer::timeout, this, &ScenePairDialog::checkOutputs);
	}

	void refresh()
	{
		if (files)
			return;
		obs_frontend_source_list list = {};
		obs_frontend_get_scenes(&list);
		for (size_t i = 0; i < selectors.size(); ++i) {
			auto *selector = selectors[i];
			auto previous = selector->currentData();
			selector->clear();
			for (size_t j = 0; j < list.sources.num; ++j) {
				auto *scene = list.sources.array[j];
				selector->addItem(obs_source_get_name(scene), QByteArray(obs_source_get_uuid(scene)));
			}
			int index = selector->findData(previous);
			selector->setCurrentIndex(index >= 0 ? index : static_cast<int>(i));
		}
		obs_frontend_source_list_free(&list);
		button->setEnabled(validSelection());
		if (selectors[0]->count() < 2)
			status->setText(obs_module_text("ScenePair.NeedScenes"));
		else if (status->text() == obs_module_text("ScenePair.NeedScenes"))
			status->clear();
	}

	void finish()
	{
		if (!files)
			return;
		monitor.stop();
		files.reset();
		button->setText(obs_module_text("Start"));
		for (auto *selector : selectors)
			selector->setEnabled(true);
		const char *message = interrupted ? "ScenePair.Interrupted" : "ScenePair.Finished";
		status->setText(QString::fromUtf8(obs_module_text(message)).arg(directory));
		refresh();
		if (interrupted)
			show();
	}

	void sceneListChanged()
	{
		if (files && !stopping) {
			for (auto *selector : selectors) {
				OBSSourceAutoRelease scene = obs_get_source_by_uuid(selector->currentData().toByteArray().constData());
				if (!scene || obs_source_removed(scene)) {
					interrupted = true;
					stop();
					break;
				}
			}
		} else if (isVisible()) {
			refresh();
		}
	}
};

QPointer<ScenePairDialog> dialog;

void frontendEvent(enum obs_frontend_event event, void *)
{
	if (!dialog)
		return;
	switch (event) {
	case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		dialog->sceneListChanged();
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
	case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
		dialog->finish();
		break;
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
	case OBS_FRONTEND_EVENT_EXIT:
		delete dialog.data();
		break;
	default:
		break;
	}
}
} // namespace

extern "C" void InitScenePairRecording(void)
{
	auto *action = static_cast<QAction *>(obs_frontend_add_tools_menu_qaction(obs_module_text("ScenePair")));
	dialog = new ScenePairDialog(static_cast<QWidget *>(obs_frontend_get_main_window()));
	QObject::connect(action, &QAction::triggered, dialog.data(), [] {
		dialog->refresh();
		dialog->show();
		dialog->raise();
		dialog->activateWindow();
	});
	obs_frontend_add_event_callback(frontendEvent, nullptr);
}

extern "C" void FreeScenePairRecording(void)
{
	if (dialog) {
		obs_frontend_remove_event_callback(frontendEvent, nullptr);
		delete dialog.data();
	}
}
