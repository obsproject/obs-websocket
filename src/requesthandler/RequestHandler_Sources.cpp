/*
obs-websocket
Copyright (C) 2016-2021 Stephane Lepin <stephane.lepin@gmail.com>
Copyright (C) 2020-2021 Kyle Manning <tt2468@gmail.com>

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

#include <chrono>
#include <thread>

#include <QBuffer>
#include <QScopeGuard>
#include <QImageWriter>
#include <QFileInfo>
#include <QImage>
#include <QDir>

#include "RequestHandler.h"

// A null source captures the main canvas after composition and transitions.
static QImage TakeScreenshot(obs_source_t *source, uint32_t requestedWidth, uint32_t requestedHeight, bool canYield)
{
	obs_enter_graphics();
	const auto leaveGraphics = qScopeGuard([] { obs_leave_graphics(); });

	gs_texture_t *texture = nullptr;
	if (!source) {
		// obs_get_main_texture assumes the main canvas has an active video mix.
		obs_video_info info;
		if (!obs_get_video_info(&info))
			return {};
		texture = obs_get_main_texture();
		if (!texture)
			return {};
	}

	const uint32_t sourceWidth = source ? obs_source_get_width(source) : gs_texture_get_width(texture);
	const uint32_t sourceHeight = source ? obs_source_get_height(source) : gs_texture_get_height(texture);
	if (!sourceWidth || !sourceHeight) {
		// Unloaded sources can still be requested at an explicit size.
		if (!source || !requestedWidth || !requestedHeight)
			return {};
		QImage empty(requestedWidth, requestedHeight, QImage::Format_RGBA8888);
		empty.fill(Qt::transparent);
		return empty;
	}

	uint32_t width = requestedWidth ? requestedWidth : sourceWidth;
	uint32_t height = requestedHeight ? requestedHeight : sourceHeight;
	if (requestedWidth && !requestedHeight)
		height = uint64_t(width) * sourceHeight / sourceWidth;
	else if (requestedHeight && !requestedWidth)
		width = uint64_t(height) * sourceWidth / sourceHeight;
	if (!width || !height)
		return {};

	// Stage a native-size SDR program frame directly. Scaling and HDR to SDR
	// conversion go through libobs, as does rendering an individual source.
	gs_color_format format = texture ? gs_texture_get_color_format(texture) : GS_RGBA;
	gs_texrender_t *render = nullptr;
	const auto destroyRender = qScopeGuard([&] {
		if (render)
			gs_texrender_destroy(render);
	});
	const bool canCopy = format == GS_RGBA || (format == GS_BGRA && Q_BYTE_ORDER == Q_LITTLE_ENDIAN);
	if (source || width != sourceWidth || height != sourceHeight || !canCopy) {
		format = GS_RGBA;
		render = gs_texrender_create(format, GS_ZS_NONE);
		if (!render || !gs_texrender_begin(render, width, height))
			return {};

		vec4 background;
		vec4_zero(&background);
		gs_clear(GS_CLEAR_COLOR, &background, 0.0f, 0);
		gs_ortho(0.0f, (float)sourceWidth, 0.0f, (float)sourceHeight, -100.0f, 100.0f);

		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
		if (source) {
			obs_source_inc_showing(source);
			obs_source_video_render(source);
			obs_source_dec_showing(source);
		} else {
			obs_render_main_texture();
		}
		gs_blend_state_pop();
		gs_texrender_end(render);
		texture = gs_texrender_get_texture(render);
	}

	gs_stagesurf_t *surface = gs_stagesurface_create(width, height, format);
	if (!surface)
		return {};
	const auto destroySurface = qScopeGuard([&] { gs_stagesurface_destroy(surface); });
	gs_stage_texture(surface, texture);

	// Only this request owns the staging surface. OpenGL can run the
	// transfer while we yield the context. Mapping still synchronizes if
	// the GPU needs longer. Metal completes the transfer during staging.
	const int device = gs_get_device_type();
	// Skip the scheduling delay for thumbnails smaller than 1 MiB.
	if (canYield && device == GS_DEVICE_OPENGL && uint64_t(width) * height >= 512 * 512) {
		gs_flush();
		obs_leave_graphics();
		const auto reenter = qScopeGuard([] { obs_enter_graphics(); });
		std::this_thread::sleep_for(std::chrono::microseconds(500));
	}

	uint8_t *data = nullptr;
	uint32_t stride = 0;
	if (!gs_stagesurface_map(surface, &data, &stride))
		return {};
	const auto unmap = qScopeGuard([&] { gs_stagesurface_unmap(surface); });

	// Match OBS's opaque program screenshot while retaining alpha for sources.
	// RGB32 stores the color channels in BGR order on little-endian platforms.
	QImage::Format imageFormat = QImage::Format_RGBA8888;
	if (!source)
		imageFormat = format == GS_BGRA ? QImage::Format_RGB32 : QImage::Format_RGBX8888;

	// A D3D11 device rebuild can invalidate mapped storage. Keep that
	// backend locked. Re-enter before unmapping on every exit path.
	const QImage mapped(static_cast<const uchar *>(data), width, height, stride, imageFormat);
	if (!canYield || (device != GS_DEVICE_OPENGL && device != GS_DEVICE_METAL))
		return mapped.copy();

	obs_leave_graphics();
	const auto reenter = qScopeGuard([] { obs_enter_graphics(); });
	return mapped.copy();
}

bool IsImageFormatValid(std::string format)
{
	QByteArrayList supportedFormats = QImageWriter::supportedImageFormats();
	return supportedFormats.contains(format.c_str());
}

/**
 * Gets the active and show state of a source.
 *
 * **Compatible with inputs and scenes.**
 *
 * @requestField ?canvasUuid | String | UUID of the canvas the source is in, if using sourceName field
 * @requestField ?sourceName | String | Name of the source to get the active state of
 * @requestField ?sourceUuid | String | UUID of the source to get the active state of
 *
 * @responseField videoActive  | Boolean | Whether the source is showing in Program
 * @responseField videoShowing | Boolean | Whether the source is showing in the UI (Preview, Projector, Properties)
 *
 * @requestType GetSourceActive
 * @complexity 2
 * @rpcVersion -1
 * @initialVersion 5.0.0
 * @api requests
 * @category sources
 */
RequestResult RequestHandler::GetSourceActive(const Request &request)
{
	RequestStatus::RequestStatus statusCode;
	std::string comment;
	OBSSourceAutoRelease source = request.AcquireSource("canvasUuid", "sourceName", "sourceUuid", statusCode, comment);
	if (!source)
		return RequestResult::Error(statusCode, comment);

	if (obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT && obs_source_get_type(source) != OBS_SOURCE_TYPE_SCENE)
		return RequestResult::Error(RequestStatus::InvalidResourceType, "The specified source is not an input or a scene.");

	json responseData;
	responseData["videoActive"] = obs_source_active(source);
	responseData["videoShowing"] = obs_source_showing(source);
	return RequestResult::Success(responseData);
}

/**
 * Gets a Base64-encoded screenshot of a source.
 *
 * Omit both dimensions for the full source resolution. Specify one dimension to preserve the aspect ratio,
 * or both to request an exact size.
 *
 * **Compatible with inputs and scenes.**
 *
 * @requestField ?canvasUuid              | String | UUID of the canvas the source is in, if using sourceName field
 * @requestField ?sourceName              | String | Name of the source to take a screenshot of
 * @requestField ?sourceUuid              | String | UUID of the source to take a screenshot of
 * @requestField imageFormat              | String | Image compression format to use. Use `GetVersion` to get compatible image formats
 * @requestField ?imageWidth              | Number | Width to scale the screenshot to                                                                                         | >= 8, <= 4096 | Source value is used
 * @requestField ?imageHeight             | Number | Height to scale the screenshot to                                                                                        | >= 8, <= 4096 | Source value is used
 * @requestField ?imageCompressionQuality | Number | Compression quality to use. 0 for high compression, 100 for uncompressed. -1 to use "default" (whatever that means, idk) | >= -1, <= 100 | -1
 *
 * @responseField imageData | String | Base64-encoded screenshot
 *
 * @requestType GetSourceScreenshot
 * @complexity 4
 * @rpcVersion -1
 * @initialVersion 5.0.0
 * @api requests
 * @category sources
 */
RequestResult RequestHandler::GetSourceScreenshot(const Request &request)
{
	return ProcessScreenshot(request, ScreenshotType::Source);
}

RequestResult RequestHandler::ProcessScreenshot(const Request &request, ScreenshotType type)
{
	RequestStatus::RequestStatus statusCode;
	std::string comment;
	OBSSourceAutoRelease source;
	if (type != ScreenshotType::Program) {
		source = request.AcquireSource("canvasUuid", "sourceName", "sourceUuid", statusCode, comment);
		if (!source)
			return RequestResult::Error(statusCode, comment);
	}

	const bool saveToFile = type == ScreenshotType::SaveSource;
	if (!request.ValidateString("imageFormat", statusCode, comment) ||
	    (saveToFile && !request.ValidateString("imageFilePath", statusCode, comment)))
		return RequestResult::Error(statusCode, comment);

	if (source && obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT && obs_source_get_type(source) != OBS_SOURCE_TYPE_SCENE)
		return RequestResult::Error(RequestStatus::InvalidResourceType, "The specified source is not an input or a scene.");

	std::string imageFormat = request.RequestData["imageFormat"];

	if (!IsImageFormatValid(imageFormat))
		return RequestResult::Error(RequestStatus::InvalidRequestField,
					    "Your specified image format is invalid or not supported by this system.");

	QFileInfo filePathInfo;
	if (saveToFile) {
		std::string imageFilePath = request.RequestData["imageFilePath"];
		filePathInfo.setFile(QString::fromStdString(imageFilePath));
		if (!filePathInfo.absoluteDir().exists())
			return RequestResult::Error(RequestStatus::ResourceNotFound,
						    "The directory for your file path does not exist.");
	}

	uint32_t requestedWidth{0};
	uint32_t requestedHeight{0};
	int compressionQuality{-1};

	if (request.Contains("imageWidth")) {
		if (!request.ValidateOptionalNumber("imageWidth", statusCode, comment, 8, 4096))
			return RequestResult::Error(statusCode, comment);

		requestedWidth = request.RequestData["imageWidth"];
	}

	if (request.Contains("imageHeight")) {
		if (!request.ValidateOptionalNumber("imageHeight", statusCode, comment, 8, 4096))
			return RequestResult::Error(statusCode, comment);

		requestedHeight = request.RequestData["imageHeight"];
	}

	if (request.Contains("imageCompressionQuality")) {
		if (!request.ValidateOptionalNumber("imageCompressionQuality", statusCode, comment, -1, 100))
			return RequestResult::Error(statusCode, comment);

		compressionQuality = request.RequestData["imageCompressionQuality"];
	}

	// Only yield for WebSocket workers, which drain before module unload.
	// Plugin API callers have no session. SerialFrame runs on the graphics
	// thread, and a nested call must preserve its caller's context.
	const bool canYield = _session && !gs_get_context() && !obs_in_task_thread(OBS_TASK_GRAPHICS);
	QImage renderedImage = TakeScreenshot(source, requestedWidth, requestedHeight, canYield);
	if (renderedImage.isNull())
		return RequestResult::Error(RequestStatus::RequestProcessingFailed, "Failed to render screenshot.");

	if (saveToFile) {
		if (!renderedImage.save(filePathInfo.absoluteFilePath(), imageFormat.c_str(), compressionQuality))
			return RequestResult::Error(RequestStatus::RequestProcessingFailed, "Failed to save screenshot.");
		return RequestResult::Success();
	}

	QByteArray encodedImgBytes;
	QBuffer buffer(&encodedImgBytes);
	buffer.open(QBuffer::WriteOnly);

	if (!renderedImage.save(&buffer, imageFormat.c_str(), compressionQuality))
		return RequestResult::Error(RequestStatus::RequestProcessingFailed, "Failed to encode screenshot.");

	buffer.close();

	QString encodedPicture = QString("data:image/%1;base64,").arg(imageFormat.c_str()).append(encodedImgBytes.toBase64());

	json responseData;
	responseData["imageData"] = encodedPicture.toStdString();
	return RequestResult::Success(responseData);
}

/**
 * Saves a screenshot of a source to the filesystem.
 *
 * Omit both dimensions for the full source resolution. Specify one dimension to preserve the aspect ratio,
 * or both to request an exact size.
 *
 * **Compatible with inputs and scenes.**
 *
 * @requestField ?canvasUuid              | String | UUID of the canvas the source is in, if using sourceName field
 * @requestField ?sourceName              | String | Name of the source to take a screenshot of
 * @requestField ?sourceUuid              | String | UUID of the source to take a screenshot of
 * @requestField imageFormat              | String | Image compression format to use. Use `GetVersion` to get compatible image formats
 * @requestField imageFilePath            | String | Path to save the screenshot file to. Eg. `C:\Users\user\Desktop\screenshot.png`
 * @requestField ?imageWidth              | Number | Width to scale the screenshot to                                                                                         | >= 8, <= 4096 | Source value is used
 * @requestField ?imageHeight             | Number | Height to scale the screenshot to                                                                                        | >= 8, <= 4096 | Source value is used
 * @requestField ?imageCompressionQuality | Number | Compression quality to use. 0 for high compression, 100 for uncompressed. -1 to use "default" (whatever that means, idk) | >= -1, <= 100 | -1
 *
 * @requestType SaveSourceScreenshot
 * @complexity 3
 * @rpcVersion -1
 * @initialVersion 5.0.0
 * @api requests
 * @category sources
 */
RequestResult RequestHandler::SaveSourceScreenshot(const Request &request)
{
	return ProcessScreenshot(request, ScreenshotType::SaveSource);
}

// Intentionally undocumented
RequestResult RequestHandler::GetSourcePrivateSettings(const Request &request)
{
	RequestStatus::RequestStatus statusCode;
	std::string comment;
	OBSSourceAutoRelease source = request.AcquireSource("canvasUuid", "sourceName", "sourceUuid", statusCode, comment);
	if (!source)
		return RequestResult::Error(statusCode, comment);

	OBSDataAutoRelease privateSettings = obs_source_get_private_settings(source);

	json responseData;
	responseData["sourceSettings"] = Utils::Json::ObsDataToJson(privateSettings);

	return RequestResult::Success(responseData);
}

// Intentionally undocumented
RequestResult RequestHandler::SetSourcePrivateSettings(const Request &request)
{
	RequestStatus::RequestStatus statusCode;
	std::string comment;
	OBSSourceAutoRelease source = request.AcquireSource("canvasUuid", "sourceName", "sourceUuid", statusCode, comment);
	if (!source || !request.ValidateObject("sourceSettings", statusCode, comment, true))
		return RequestResult::Error(statusCode, comment);

	OBSDataAutoRelease privateSettings = obs_source_get_private_settings(source);

	OBSDataAutoRelease newSettings = Utils::Json::JsonToObsData(request.RequestData["sourceSettings"]);

	// Always overlays to prevent destroying internal source data unintentionally
	obs_data_apply(privateSettings, newSettings);

	return RequestResult::Success();
}
