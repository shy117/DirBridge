#ifndef DIRBRIDGE_TESTS_UI_FILE_PANEL_PREVIEW_CHECKS_H
#define DIRBRIDGE_TESTS_UI_FILE_PANEL_PREVIEW_CHECKS_H

class FilePanel;

/**
 * @brief 检查共用界面和文件面板操作，无需构建或启动主窗口。
 * @param local 使用临时目录的本地面板。
 * @param remote 接到假后端的远程面板。
 * @return 界面、导航、排序、重命名和拖放均符合预期时返回 true。
 */
bool checkFilePanelPreview(FilePanel &local, FilePanel &remote);

#endif
