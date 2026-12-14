#pragma once

#include <zwidget/core/widget.h>

#define RENDER_BACKENDS

class LauncherWindow;
class TextLabel;
class CheckboxLabel;
class ListView;
class TextEdit;
class PushButton;

class SettingsPage : public Widget
{
public:
	SettingsPage(LauncherWindow* launcher, int* autoloadflags);
	void UpdateLanguage();

	void Save();

private:
	void OnLanguageChanged(int i);
	void OnGeometryChanged() override;
	void SaveModPaths();
	void AddModFolder();

	LauncherWindow* Launcher = nullptr;

	TextLabel* LangLabel = nullptr;
	TextLabel* GeneralLabel = nullptr;
	TextLabel* ExtrasLabel = nullptr;
	CheckboxLabel* FullscreenCheckbox = nullptr;
	CheckboxLabel* DisableAutoloadCheckbox = nullptr;
	CheckboxLabel* DontAskAgainCheckbox = nullptr;
	CheckboxLabel* LightsCheckbox = nullptr;
	CheckboxLabel* BrightmapsCheckbox = nullptr;
	CheckboxLabel* WidescreenCheckbox = nullptr;
#ifdef RENDER_BACKENDS
	TextLabel* BackendLabel = nullptr;
	CheckboxLabel* VulkanCheckbox = nullptr;
	CheckboxLabel* OpenGLCheckbox = nullptr;
	CheckboxLabel* GLESCheckbox = nullptr;
	CheckboxLabel* D3D12Checkbox = nullptr;
#endif
	ListView* LangList = nullptr;
	TextLabel* ModPathsLabel = nullptr;
	TextEdit* ModPathsEdit = nullptr;
	PushButton* AddFolderButton = nullptr;

	int* AutoloadFlags = nullptr;

	TArray<std::pair<FString, FString>> languages;
	bool hideLanguage = false;
};
