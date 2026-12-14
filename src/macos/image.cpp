#include <rapport/sys.h>
#include <rapport/widgets.h>

#include <QBuffer>
#include <QImageReader>

namespace rap::sys
{

std::optional<decoded_image> decode_image(std::span<const uint8_t> bytes)
{
    if (bytes.empty()) return std::nullopt;
    QBuffer buffer;
    buffer.setData(QByteArray::fromRawData(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    if (!buffer.open(QIODevice::ReadOnly)) return std::nullopt;
    QImageReader reader(&buffer);
    const QSize size = reader.size();
    if (size.isEmpty() || size.width() > 8192 || size.height() > 8192) return std::nullopt;
    const QImage image = reader.read().convertToFormat(QImage::Format_ARGB32_Premultiplied);
    if (image.isNull() || image.size() != size) return std::nullopt;
    return decoded_image{image.width(), image.height(), pixel_format::bgra8_premultiplied,
                         {image.constBits(), image.constBits() + image.sizeInBytes()}};
}

}  // namespace rap::sys
