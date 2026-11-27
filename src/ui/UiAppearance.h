#ifndef DIRBRIDGE_UI_APPEARANCE_H
#define DIRBRIDGE_UI_APPEARANCE_H

#include <QApplication>
#include <QIcon>
#include <QIconEngine>
#include <QPainter>
#include <QVariant>

namespace ui_appearance
{
enum class Theme
{
    System,
    Light,
    Dark
};

inline Theme theme()
{
    const auto *app = QApplication::instance();
    return app == nullptr ? Theme::System : static_cast<Theme>(app->property("dirbridgeTheme").toInt());
}

namespace detail
{
/** @brief 在绘制时调整单色图标，使已创建的控件也能随应用样式切换。 */
class MonochromeIconEngine final : public QIconEngine
{
public:
    explicit MonochromeIconEngine(const QIcon &source) : m_source(source)
    {
    }

    QIconEngine *clone() const override
    {
        return new MonochromeIconEngine(m_source);
    }

    QSize actualSize(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        return m_source.actualSize(size, mode, state);
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        const bool dark = theme() == Theme::Dark;
        QPixmap image = m_source.pixmap(size, dark && mode == QIcon::Disabled ? QIcon::Normal : mode, state);
        if (dark && !image.isNull())
        {
            QPainter painter(&image);
            painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
            painter.fillRect(QRectF(QPointF(), QSizeF(image.size()) / image.devicePixelRatio()),
                mode == QIcon::Disabled ? QColor("#969aa5") : QColor("#e1e5ef"));
        }
        return image;
    }

    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override
    {
        if (theme() == Theme::Dark)
        {
            painter->drawPixmap(rect, pixmap(rect.size() * painter->device()->devicePixelRatioF(), mode, state));
        }
        else
        {
            m_source.paint(painter, rect, Qt::AlignCenter, mode, state);
        }
    }

private:
    QIcon m_source;
};
}

/**
 * @brief 为单色操作图标提供深色样式下的高对比度前景色。
 * @param source 原始图标，用其透明通道保留形状。
 * @return 随当前样式绘制的图标；系统默认和浅色沿用原图。
 */
inline QIcon monochromeIcon(const QIcon &source)
{
    return source.isNull() ? source : QIcon(new detail::MonochromeIconEngine(source));
}

inline QIcon fluentIcon(const QString &name)
{
    return monochromeIcon(QIcon(QString(":/icons/fluent/%1_24_regular.svg").arg(name)));
}
}

#endif
