
#pragma once

#include "Datetime.h"
#include "StringUtils.h"
#include "ProcessUtility.h"

#include <optional>
#include <queue>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>
#include <fstream>
#include <regex>
#include <shared_mutex>
#include <unordered_map>

#include "nlohmann/json.hpp"

class FFMpegEngine {
private:
	void ffmpegLineCallback(const std::string_view& ffmpegLine);
public:
	class CallbackData {
	public:
		// evento segnalato da un filtro ffmpeg (es. blackdetect)
		struct FilterEvent
		{
			std::string _name;	// nome del filtro che ha generato l'evento (es. "blackdetect")
			uint32_t _count{};	// numero di eventi dello stesso tipo ricevuti dall'ultimo pop
			std::chrono::system_clock::time_point _firstReceivedTime{}; // momento in cui è stato ricevuto il primo evento
		};

		CallbackData() = default;

		std::shared_ptr<CallbackData> clone()
		{
			std::shared_lock locker(_callbackDataMutex);

			auto clonedData = std::make_shared<CallbackData>();

			clonedData->_finished = _finished;

			clonedData->_startTime = _startTime;
			clonedData->_endTime = _endTime;
			clonedData->_outputFfmpegPathFileName = _outputFfmpegPathFileName;
			clonedData->_processedFrames = _processedFrames;
			clonedData->_framePerSeconds = _framePerSeconds;
			clonedData->_processedOutputTimestampMilliSecs = _processedOutputTimestampMilliSecs;
			clonedData->_speed = _speed;
			clonedData->_dropFrames = _dropFrames;
			clonedData->_dupFrames = _dupFrames;
			clonedData->_stream_0_0_q = _stream_0_0_q;
			clonedData->_stream_1_0_q = _stream_1_0_q;
			clonedData->_processedSizeKBps = _processedSizeKBps;
			clonedData->_bitRateKbps = _bitRateKbps;
			clonedData->_progressPercent = _progressPercent;
			clonedData->_avgBitRateKbps = _avgBitRateKbps;
			clonedData->_errorMessages = _errorMessages;

			clonedData->_urlForbidden = _urlForbidden;
			clonedData->_urlNotFound = _urlNotFound;
			clonedData->_nonMonotonousDts = _nonMonotonousDts;
			clonedData->_tlsError = _tlsError;
			clonedData->_openResourceError = _openResourceError;
			clonedData->_segmentFailedTooManyTimes = _segmentFailedTooManyTimes;
			clonedData->_timestampDiscontinuityCount = _timestampDiscontinuityCount;
			clonedData->_discontinuities = _discontinuities;
			clonedData->_ioEndOfFile = _ioEndOfFile;
			clonedData->_readRateLagSeconds = _readRateLagSeconds;
			clonedData->_readRateLagPts = _readRateLagPts;
			clonedData->_readRateLagTime = _readRateLagTime;
			clonedData->_lastReadRateLagStoredTime = _lastReadRateLagStoredTime;

			clonedData->_signal = _signal;

			clonedData->_filterEvents = _filterEvents;
			clonedData->_blackDetect_minDurationSecs = _blackDetect_minDurationSecs;
			clonedData->_blackDetect_startTime = _blackDetect_startTime;
			clonedData->_blackDetect_eventGenerated = _blackDetect_eventGenerated;

			return clonedData;
		}

		void setOutputFfmpegPathFileName(const std::string &outputFfmpegPathFileName)
		{
			std::unique_lock locker(_callbackDataMutex);
			_outputFfmpegPathFileName = outputFfmpegPathFileName;
		}

		static constexpr int32_t maxErrorsStored = 50;
		// Ritorna true se il messaggio è stato memorizzato in _errorMessages, false se è stato scartato
		// (oggi succede solo per i messaggi 'Resumed reading at pts' troppo ravvicinati, vedi sotto)
		bool pushErrorMessage(const std::string& errorMessage)
		{
			std::unique_lock locker(_callbackDataMutex);
			const std::string lowerErrorMessage = StringUtils::lowerCase(errorMessage);

			// [aist#0:1/aac @ 0x5bf18afbc5c0] Resumed reading at pts 3231.187 with rate 1.050 after a lag of 93.723s
			// Scenario:
			// Il messaggio è generato da -readrate/-readrate_catchup: ffmpeg è rimasto indietro rispetto al tempo reale
			// di 'lag' secondi e riprende a leggere alla velocità 'rate' per recuperare.
			// Un messaggio con lag piccolo (es. 0.3s) è normale e transitorio.
			// Abbiamo visto invece lo scenario in cui il pts rimane fermo (es. 3231.187) e il lag cresce esattamente
			// quanto il tempo reale (+0.32s ogni 0.32s, fino a oltre 90s): lo stream non riceve più pacchetti e il
			// catchup (1.05) non può recuperare nulla. In questo caso serve un restart: lo decide FFMPEGEncoderDaemons
			// se il lag supera monitoring.readRateLag.maxLagInSeconds (vedi getReadRateLagSeconds).
			// Quando ffmpeg è in ritardo il messaggio arriva ~3 volte al secondo: per non riempire _errorMessages
			// (max 50) e scartare errori più significativi, ne memorizziamo al massimo uno ogni _readRateLagStoreInterval.
			if (lowerErrorMessage.find("resumed reading at pts") != std::string::npos)
			{
				static const std::regex readRateLagRegex(
					R"(resumed reading at pts (-?[0-9.]+) with rate [0-9.]+ after a lag of ([0-9.]+)s)");
				if (std::smatch match; std::regex_search(lowerErrorMessage, match, readRateLagRegex))
				{
					try
					{
						// non salviamo il rate
						_readRateLagPts = std::stod(match[1].str());
						_readRateLagSeconds = std::stod(match[2].str());
						_readRateLagTime = std::chrono::steady_clock::now();
					}
					catch (...)
					{
						// formato numerico inatteso: ignoriamo il valore
					}
				}

				const auto now = std::chrono::steady_clock::now();
				if (_lastReadRateLagStoredTime && now - *_lastReadRateLagStoredTime < _readRateLagStoreInterval)
					return false;
				_lastReadRateLagStoredTime = now;
			}

			if (_errorMessages.size() >= maxErrorsStored)
				_errorMessages.pop();
			_errorMessages.push(errorMessage);
			if (!_urlForbidden && lowerErrorMessage.find("403 forbidden") != std::string::npos)
				_urlForbidden = true;
			if (!_urlNotFound && lowerErrorMessage.find("404 not found") != std::string::npos)
				_urlNotFound = true;
			if (!_nonMonotonousDts && lowerErrorMessage.find("non-monotonous dts in output stream") != std::string::npos)
				_nonMonotonousDts = true;
			if (!_tlsError && lowerErrorMessage.find("tlsv1 alert internal error") != std::string::npos)
				_tlsError = true;
			if (!_openResourceError && lowerErrorMessage.find("unable to open resource") != std::string::npos)
				_openResourceError = true;
			// [hls @ 0x...] Segment 123 of playlist 0 failed too many times, skipping
			// regex_search (e non regex_match) perchè il messaggio contiene anche il prefisso data/pattern e il contesto ffmpeg;
			// pattern in minuscolo perchè confrontato con lowerErrorMessage
			if (!_segmentFailedTooManyTimes && regex_search(lowerErrorMessage, std::regex("segment .* failed too many times, skipping")))
				_segmentFailedTooManyTimes = true;
			// [vist#0:4/h264 @ 0x55562ce99140] timestamp discontinuity (stream id=3): -20048800, new offset= 82
			// [aist#0:0/aac @ 0x55562ced7800] timestamp discontinuity (stream id=0): 20048803, new offset= -20048721
			// [vist#0:4/h264 @ 0x55562ce99140] timestamp discontinuity (stream id=3): -20048800, new offset= 79
			// [aist#0:0/aac @ 0x55562ced7800] timestamp discontinuity (stream id=0): 20048804, new offset= -20048725
			// [vist#0:4/h264 @ 0x55562ce99140] timestamp discontinuity (stream id=3): -20048800, new offset= 75
			// [aist#0:0/aac @ 0x55562ced7800] timestamp discontinuity (stream id=0): 20048803, new offset= -20048728
			// [vist#0:4/h264 @ 0x55562ce99140] timestamp discontinuity (stream id=3): -20048811, new offset= 83
			// [aist#0:0/aac @ 0x55562ced7800] timestamp discontinuity (stream id=0): 20048803, new offset= -20048720
			// ...
			// Scenario:
			// Abbiamo tanti messaggi "timestamp discontinuity" (vedi sopra)
			// con i valori frame=, size=, time= corretti.
			// Indica che lo streaming sta andando avanti ma mancano tanti timestamp.
			// Questo messaggio di per se non richiede un restart, servirebbe il restart se
			// 1. ≥ N volte in M secondi
			// 2. dup crescente + discontinuity
			if (lowerErrorMessage.find("timestamp discontinuity") != std::string::npos)
			{
				_timestampDiscontinuityCount++;

				// finchè non abbiamo un nuovo discontinuity, _discontinuities non sarà aggiornato. Penso vada bene.
				const auto now = std::chrono::steady_clock::now();
				_discontinuities.push_back(now);
				{
					while (!_discontinuities.empty() && now - _discontinuities.front() > _timestampDiscontinuitiTimeWindow)
						_discontinuities.pop_front();
				}
			}
			// [tls @ 0x736e483b7e40] IO error: End of file
			// Scenario:
			// La connessione TLS verso il sorgente è caduta (es. URL firmati che scadono).
			// Il reconnect automatico di ffmpeg non rinegozia il token → restart necessario.
			// Restart se ≥ N occorrenze in M secondi (default: 3 in 10s).
			if (lowerErrorMessage.find("io error: end of file") != std::string::npos)
			{
				const auto now = std::chrono::steady_clock::now();
				_ioEndOfFile.push_back(now);
				while (!_ioEndOfFile.empty() && now - _ioEndOfFile.front() > _ioEndOfFileTimeWindow)
					_ioEndOfFile.pop_front();
			}

			return true;
		}

		void addFilterEvent(const std::string& name)
		{
			std::unique_lock locker(_callbackDataMutex);
			addFilterEventNoLock(name);
		}

		// ritorna l'evento (se ricevuto) e resetta le info relative all'evento
		std::optional<FilterEvent> popFilterEvent(const std::string& name)
		{
			std::unique_lock locker(_callbackDataMutex);
			const auto it = _filterEvents.find(name);
			if (it == _filterEvents.end())
				return std::nullopt;
			FilterEvent filterEvent = std::move(it->second);
			_filterEvents.erase(it);
			return filterEvent;
		}

		// durata minima (blackdetect=d=) che un nero deve avere per generare l'evento blackdetect
		void setBlackDetectMinDurationSecs(const std::optional<double> blackMinDurationSecs)
		{
			std::unique_lock locker(_callbackDataMutex);
			_blackDetect_minDurationSecs = blackMinDurationSecs;
		}

		double getBlackDetectMinDurationSecs()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _blackDetect_minDurationSecs ? *_blackDetect_minDurationSecs : -1.0;
		}


		void reset()
		{
			std::unique_lock locker(_callbackDataMutex);

			if (_ffmpegOutputLogFile)
				_ffmpegOutputLogFile.close();

			_outputFfmpegPathFileName = "";
			_startTime = std::nullopt;
			_endTime = std::nullopt;
			_processedFrames = 0;
			_framePerSeconds = 0.0;
			_processedOutputTimestampMilliSecs = std::chrono::milliseconds(0);
			_speed = 0.0;
			_dropFrames = 0;
			_dupFrames = 0;
			_stream_0_0_q = 0.0;
			_stream_1_0_q = 0.0;
			_processedSizeKBps = 0;
			_bitRateKbps = 0.0;
			_progressPercent = std::nullopt;
			_avgBitRateKbps = 0.0;

			_urlForbidden = false;
			_urlNotFound = false;
			_nonMonotonousDts = false;
			_tlsError = false;
			_openResourceError = false;
			_segmentFailedTooManyTimes = false;
			_timestampDiscontinuityCount = 0;
			_discontinuities.clear();
			_ioEndOfFile.clear();
			_readRateLagSeconds = 0.0;
			_readRateLagPts = 0.0;
			_readRateLagTime = std::nullopt;
			_lastReadRateLagStoredTime = std::nullopt;

			_signal = std::nullopt;

			_filterEvents.clear();
			_blackDetect_minDurationSecs = std::nullopt;
			_blackDetect_startTime = std::nullopt;
			_blackDetect_eventGenerated = false;

			_finished = std::nullopt;

			while (!_errorMessages.empty())
				_errorMessages.pop();
		}

		nlohmann::json toJson(const bool errorMessagesToBeReset = false)
		{
			std::shared_lock locker(_callbackDataMutex);

			if (!_finished) // indica che Data non è stato usato
				return nullptr;
			nlohmann::json root;
			root["outputFfmpegPathFileName"] = _outputFfmpegPathFileName;
			root["processedFrames"] = _processedFrames;
			root["framePerSeconds"] = _framePerSeconds;
			root["processedOutputTimestampMilliSecs"] = _processedOutputTimestampMilliSecs.count();
			root["speed"] = _speed;
			root["dropFrames"] = _dropFrames;
			root["dupFrames"] = _dupFrames;
			root["stream_0_0_q"] = _stream_0_0_q;
			root["stream_1_0_q"] = _stream_1_0_q;
			root["processedSizeKBps"] = _processedSizeKBps;
			root["bitRateKbps"] = _bitRateKbps;
			root["avgBitRateKbps"] = _avgBitRateKbps;
			root["urlForbidden"] = _urlForbidden;
			root["urlNotFound"] = _urlNotFound;
			root["nonMonotonousDts"] = _nonMonotonousDts;
			root["timestampDiscontinuityCount"] = _timestampDiscontinuityCount;
			root[std::format("timestampDiscontinuityCount in {} seconds", _timestampDiscontinuitiTimeWindow)] = _discontinuities.size();
			root[std::format("ioEndOfFileCount in {} seconds", _ioEndOfFileTimeWindow)] = _ioEndOfFile.size();
			if (_readRateLagTime)
			{
				root["readRateLagSeconds"] = _readRateLagSeconds;
				root["readRateLagPts"] = _readRateLagPts;
				root["readRateLagAgeInSeconds"] = std::chrono::duration_cast<std::chrono::seconds>(
					std::chrono::steady_clock::now() - *_readRateLagTime).count();
			}
			else
				root["readRateLagSeconds"] = nullptr;
			root["signal"] = this->_signal ? *this->_signal : -1;
			root["finished"] = *_finished;
			if (_startTime && _endTime)
				root["elapsed"] = std::chrono::duration_cast<std::chrono::milliseconds>(*_endTime - *_startTime).count();
			else
				root["elapsed"] = nullptr;
			if (_progressPercent)
				root["progressPercent"] = *_progressPercent;
			else
				root["progressPercent"] = nullptr;

			nlohmann::json errorMessagesRoot = nlohmann::json::array();
			if (errorMessagesToBeReset)
			{
				while (!_errorMessages.empty()) {
					errorMessagesRoot.push_back(_errorMessages.front());
					_errorMessages.pop();
				}
			}
			else
			{
				auto tmp = _errorMessages;   // copia della queue
				while (!tmp.empty()) {
					errorMessagesRoot.push_back(tmp.front());
					tmp.pop();
				}
			}
			root["errorMessages"] = errorMessagesRoot;

			nlohmann::json filterEventsRoot = nlohmann::json::array();
			for (const auto &[_name, _count, _firstReceivedTime] : _filterEvents | std::views::values)
			{
				nlohmann::json filterEventRoot;
				filterEventRoot["name"] = _name;
				filterEventRoot["count"] = _count;
				filterEventRoot["firstReceivedTime"] = Datetime::timePointAsLocalString(_firstReceivedTime);
				filterEventsRoot.push_back(filterEventRoot);
			}
			root["filterEvents"] = filterEventsRoot;

			return root;
		}

		std::optional<bool> getFinished()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _finished;
		}

		std::optional<double> getProgressPercent()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _progressPercent;
		}

		std::optional<int32_t> getSignal()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _signal;
		}

		bool getUrlForbidden()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _urlForbidden;
		}

		bool getUrlNotFound()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _urlNotFound;
		}

		bool getNonMonotonousDts()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _nonMonotonousDts;
		}

		int32_t getProcessedFrames()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _processedFrames;
		}

		double getFramePerSeconds()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _framePerSeconds;
		}

		double getSpeed()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _speed;
		}

		size_t getProcessedSizeKBps()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _processedSizeKBps;
		}

		std::chrono::milliseconds getProcessedOutputTimestampMilliSecs()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _processedOutputTimestampMilliSecs;
		}

		// restart se si verificano entrambi gli errori
		bool getTlsAndOpenResourceError()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _tlsError && _openResourceError;
		}

		bool getSegmentFailedTooManyTimes()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _segmentFailedTooManyTimes;
		}

		size_t getTimestampDiscontinuityCountInTimeWindow()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _discontinuities.size();
		}

		size_t getIoEndOfFileCountInTimeWindow()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _ioEndOfFile.size();
		}

		// Ritorna il lag (secondi) dell'ultimo messaggio 'Resumed reading at pts' solo se ricevuto negli ultimi maxAge.
		// Se i messaggi smettono di arrivare (ffmpeg ha recuperato), un lag vecchio non deve causare un restart.
		std::optional<double> getReadRateLagSeconds(const std::chrono::seconds maxAge = std::chrono::seconds(10))
		{
			std::shared_lock locker(_callbackDataMutex);
			if (!_readRateLagTime || std::chrono::steady_clock::now() - *_readRateLagTime > maxAge)
				return std::nullopt;
			return _readRateLagSeconds;
		}

		// pts dell'ultimo messaggio 'Resumed reading at pts' (solo per i log)
		double getReadRateLagPts()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _readRateLagPts;
		}

		double getBitRateKbps()
		{
			std::shared_lock locker(_callbackDataMutex);
			return _bitRateKbps;
		}

	private:
		// lower case
		inline static const std::vector<std::string> errorOrWarningPatterns = {
			// errors
			"invalid data found",
			"error while decoding",
			"connection refused",
			"connection timed out",
			"network is unreachable",
			"protocol not found",
			"no such file",
			"broken pipe",
			"unknown encoder",
			"invalid argument",
			"unrecognized option",
			"timestamp discontinuity", // restart se ≥ N volte in M secondi. Es.: ≥ 5 volte in 30s oppure crescita continua per 60s
			"403 forbidden", // url forbidden
			"non-monotonous dts in output stream",
			"404 not found",	// url not found
			"ssl routines::tlsv1 alert internal error", // se si verifica questo error AND il prossimo, restart: combinazione di errori irreversibili
			"unable to open resource",
			// i pattern sono confrontati con find (non regex): '.*' non funzionerebbe.
			// [hls @ 0x...] Segment 123 of playlist 0 failed too many times, skipping
			"failed too many times, skipping", // restart: errore irreversibile

			// warnings
			"Resumed reading at pts" // [aist#0:1/aac @ 0x63698b03fcc0] Resumed reading at pts 9.752 with rate 1.050 after a lag of 0.321s
		};

        friend void FFMpegEngine::ffmpegLineCallback(const std::string_view&);

		void addFilterEventNoLock(const std::string& name)
		{
			auto [it, inserted] = _filterEvents.try_emplace(name);
			if (inserted)
			{
				it->second._name = name;
				it->second._firstReceivedTime = std::chrono::system_clock::now();
			}
			it->second._count++;
		}

		// [Parsed_metadata_1 @ 0x...] lavfi.black_start=12.48
		void blackDetect_started()
		{
			std::unique_lock locker(_callbackDataMutex);
			_blackDetect_startTime = std::chrono::steady_clock::now();
			_blackDetect_eventGenerated = false;
		}

		// [Parsed_metadata_2 @ 0x...] lavfi.black_end=15.6
		void blackDetect_ended()
		{
			std::unique_lock locker(_callbackDataMutex);
			_blackDetect_startTime = std::nullopt;
		}

		// [Parsed_blackdetect_0 @ 0x...] black_start:12.48 black_end:15.6 black_duration:3.12
		// blackdetect logga questa riga solo se black_duration >= d. Copre il caso in cui il nero sia finito
		// prima che checkBlackInProgress lo abbia rilevato (es.: encoding più veloce del real time)
		// Di seguito alcuni scenari:
		// 1. Nero continuo (canale fermo su  nero per ore)
		// 1.1. ffmpeg log
		//      [Parsed_metadata_1 @ 0x...] lavfi.black_start=12.48
		//      ...poi nessuna riga di blackdetect: il nero non finisce, quindi non arrivano black_end e black_duration.
		//      L'evento lo genera blackDetect_checkInProgress() dopo d secondi
		// 1.2. Workflow inviati (in FFMPEGEncoderDaemons.cpp)
		//      1 solo, finché ffmpeg non riparte
		// 2. Nero intermittente (es. nero ≥ d sec, poi qualche secondo di immagine, poi di nuovo nero...)
		// 2.1. ffmpeg log
		//      [Parsed_metadata_1 @ 0x...] lavfi.black_start=12.48
		//      [Parsed_metadata_2 @ 0x...] lavfi.black_end=15.6
		//      [Parsed_blackdetect_0 @0x...] black_start:12.48 black_end:15.6 black_duration:3.12
		//      [Parsed_metadata_1 @ 0x...]lavfi.black_start=21.04
		//      [Parsed_metadata_2 @ 0x...] lavfi.black_end=24.2
		//      [Parsed_blackdetect_0 @ 0x...] black_start:21.04black_end:24.2 black_duration:3.16
		// 2.2. Workflow inviati (in FFMPEGEncoderDaemons.cpp)
		//     1 per episodio, fino a uno ogni ciclo del monitor (~15 s)
		// 3. Nero continuo con ffmpeg che si riavvia (per il nero stesso o per altri motivi)
		// 3.1. ffmpeg log
		//      Run 1: [Parsed_metadata_1 @ 0x...] lavfi.black_start=0.04
		//      Run 2: [Parsed_metadata_1 @ 0x...] lavfi.black_start=0.04
		//      A ogni run c'è un nuovo black_start, senza black_end né black_duration.
		//      I pts_time ripartono da circa 0.
		// 3.2. Workflow inviati (in FFMPEGEncoderDaemons.cpp)
		//      1 per ogni restart
		// Ritorna true se l'evento è stato generato
		bool blackDetect_durationReached()
		{
			std::unique_lock locker(_callbackDataMutex);
			if (_blackDetect_eventGenerated)
				return false;
			addFilterEventNoLock("blackdetect");
			_blackDetect_eventGenerated = true;
			return true;
		}

		// chiamato ad ogni riga ricevuta da ffmpeg: genera l'evento se il nero è in corso da almeno d secondi
		// Ritorna true se l'evento è stato generato
		bool blackDetect_checkInProgress()
		{
			std::unique_lock locker(_callbackDataMutex);
			if (!_blackDetect_startTime || _blackDetect_eventGenerated || !_blackDetect_minDurationSecs)
				return false;
			if (std::chrono::steady_clock::now() - *_blackDetect_startTime < std::chrono::duration<double>(*_blackDetect_minDurationSecs))
				return false;
			addFilterEventNoLock("blackdetect");
			_blackDetect_eventGenerated = true;
			return true;
		}

		std::shared_mutex _callbackDataMutex;

		std::string _outputFfmpegPathFileName;
		std::ofstream _ffmpegOutputLogFile;

		std::optional<std::chrono::system_clock::time_point> _startTime{};
		std::optional<std::chrono::system_clock::time_point> _endTime{};

		int32_t _processedFrames{};
		double _framePerSeconds{};
		std::chrono::milliseconds _processedOutputTimestampMilliSecs{};
		double _speed{}; // Utile per capire se il server sta performando bene
		int32_t _dropFrames{};
		int32_t _dupFrames{};
		double _stream_0_0_q{};
		double _stream_1_0_q{};
		size_t _processedSizeKBps{};
		double _bitRateKbps{};
		std::optional<double> _progressPercent{}; // calcolato da noi se durata è stata settata
		double _avgBitRateKbps{};			 // calculated by us

		bool _urlForbidden{};
		bool _urlNotFound{};
		bool _nonMonotonousDts{};
		bool _tlsError{};
		bool _openResourceError{};
		bool _segmentFailedTooManyTimes{};

		uint32_t _timestampDiscontinuityCount{};
		// discontinuities: serve per capire se ≥ N volte in M secondi
		static constexpr auto _timestampDiscontinuitiTimeWindow = std::chrono::seconds(30);
		std::deque<std::chrono::steady_clock::time_point> _discontinuities; // steady_clock → immune a cambi ora / NTP

		static constexpr auto _ioEndOfFileTimeWindow = std::chrono::seconds(10);
		std::deque<std::chrono::steady_clock::time_point> _ioEndOfFile;

		// 'Resumed reading at pts X with rate R after a lag of Ys': ultimo lag/pts ricevuti e quando
		double _readRateLagSeconds{};
		double _readRateLagPts{};
		std::optional<std::chrono::steady_clock::time_point> _readRateLagTime;
		// throttle della memorizzazione in _errorMessages dei messaggi 'Resumed reading at pts'
		static constexpr auto _readRateLagStoreInterval = std::chrono::seconds(10);
		std::optional<std::chrono::steady_clock::time_point> _lastReadRateLagStoredTime;

		std::optional<int32_t> _signal{};

		// key: nome del filtro
		std::unordered_map<std::string, FilterEvent> _filterEvents;

		// blackdetect: un nero genera l'evento solo se dura almeno _blackDetect_minDurationSecs
		std::optional<double> _blackDetect_minDurationSecs{};
		std::optional<std::chrono::steady_clock::time_point> _blackDetect_startTime{}; // valorizzato se un nero è in corso
		bool _blackDetect_eventGenerated{}; // evento già generato per il nero corrente

		// nullopt se Data non è stato utilizzato
		// false se viene usato ma non è ancora terminato
		// true se viene usato ed è terminato (progress=end)
		std::optional<bool> _finished = std::nullopt;

		std::queue<std::string> _errorMessages;
	};

    class Input {
    	friend FFMpegEngine;

		std::string _source;
        std::vector<std::string> _args;
		int32_t _durationSeconds = -1;
    public:
    	Input() = default;
    	explicit Input(const std::string_view& source)
    	{
    		// se source è audio="CABLE Output (VB-Audio Virtual Cable)", dobbiamo rimuovere le virgolette per evitare problemi a ffmpeg
    		_source.clear();
    		_source.reserve(source.size());
    		std::ranges::copy_if(source, std::back_inserter(_source),
			[](char c){ return c != '"'; });
    	}
		Input& setSource(const std::string_view& source)
    	{
    		// se source è audio="CABLE Output (VB-Audio Virtual Cable)", dobbiamo rimuovere le virgolette per evitare problemi a ffmpeg
    		_source.clear();
    		_source.reserve(source.size());
    		std::ranges::copy_if(source, std::back_inserter(_source), [](char c){ return c != '"'; });
    		return *this;
    	}
		Input& setDurationSeconds(const int32_t durationSeconds) { _durationSeconds = durationSeconds; return *this; }
		Input& addArg(const std::string_view& parameter);
    	Input& addArgs(const std::string& parameters);
		void buildArgs(std::vector<std::string> &args) const;
		[[nodiscard]] std::string toSingleLine() const;
	};

    class Output {
    	friend FFMpegEngine;

    	std::string _path;

    	std::vector<std::string> _maps;
    	bool _copyAllTracks{};

        std::vector<std::string> _videoFilters;
        std::vector<std::string> _audioFilters;
        std::optional<std::string> _videoCodec;
        std::optional<std::string> _audioCodec;
        std::vector<std::string> _extraArgs;
    public:
        Output() = default;
    	explicit Output(const std::string_view& path) : _path(path) {}
		Output& setPath(const std::string_view& path) { _path = path; return *this; }
        Output& map(std::string_view m) { _maps.emplace_back(m); return *this; }
    	Output& setCopyAllTracks(const bool copyAllTracks) { _copyAllTracks = copyAllTracks; return *this; }
        Output& withVideoCodec(std::string_view c) { _videoCodec = std::string(c); return *this; }
        Output& withAudioCodec(std::string_view c) { _audioCodec = std::string(c); return *this; }
        Output& addVideoFilter(std::string_view f) { _videoFilters.emplace_back(f); return *this; }
    	size_t videoFilterSize() const { return _videoFilters.size(); }
        Output& addAudioFilter(std::string_view f) { _audioFilters.emplace_back(f); return *this; }
    	size_t audioFilterSize() const { return _audioFilters.size(); }
        Output& addArg(const std::string_view& parameter);
     	Output& addArgs(const std::string& parameters);
    	void buildArgs(std::vector<std::string>& args) const;
		[[nodiscard]] std::string toSingleLine() const;
   };

    FFMpegEngine()
    {
    	_internalCallbackData = std::make_shared<CallbackData>();
    };

    // builder
    FFMpegEngine& addGlobalArg(const std::string_view &arg);
	FFMpegEngine& addGlobalArgs(const std::string& parameters);
    Input& addInput(std::string_view source);
    Input& addInput();
    Output& addOutput(std::string_view path);
    Output& addOutput();
    FFMpegEngine& addFilterComplex(const std::string_view &fc);

    // convenience inputs
	Input& addUdpInput(const std::string_view& target, std::optional<int> listenTimeoutMilliSeconds = {});
    Input& addSrtInput(const std::string_view &target, std::optional<int> latencyMilliSeconds = {});
    Input& addRtmpInput(const std::string_view &target);
    Input& addPipeInput(const std::string_view &spec);

    // HW accel
    FFMpegEngine& enableNvenc();
    FFMpegEngine& enableVaapi(const std::string_view &device = "/dev/dri/renderD128");
    FFMpegEngine& enableVideoToolbox();

    // VAAPI convenience: prepare upload and choose codec names (adds filters/args as needed)
    // After calling this, for VAAPI outputs prefer videoCodec "h264_vaapi" or "hevc_vaapi"
    FFMpegEngine& vaapiPrepareUpload();

    // TODO: watermark
    FFMpegEngine& addWatermark(Output& out, std::string_view overlayLabel, std::string_view pos = "10:10");

    // duration for percent calculation (ms). If set, progress percent = out_time_ms / durationMilliSeconds
    void setDurationMilliSeconds(int64_t durationMilliSeconds);
	double getProgressPercent() const;

	// ---------------- Utility methods ----------------
	static std::string toSingleLine(std::vector<std::string> &args) ;

	// build command (not shell-quoted). useProgressPipe true adds -progress pipe:1
    [[nodiscard]] std::string build(bool useProgressPipe = false) const;
    [[nodiscard]] std::vector<std::string> buildArgs(bool useProgressPipe = false) const;

	void run(const std::string& ffmpegPath, ProcessUtility::ProcessId& processId,
		int &iReturnedStatus, const std::string& referenceToLog,
		const std::shared_ptr<CallbackData> &clientCallbackData = nullptr, const std::string& outputFfmpegPathFileName = "");

	[[nodiscard]] std::string toPrettyString(int indentSpaces = 2) const;
	[[nodiscard]] std::string toSingleLine(bool useProgressPipe = false) const;

	void reset();

private:
    std::vector<Input> _inputs;
    std::vector<Output> _outputs;
    std::vector<std::string> _filterComplex;
    std::vector<std::string> _globalArgs;
    std::optional<std::string> _hwAccel;
    std::optional<std::string> _vaapiDevice;

    std::optional<int64_t> _durationMilliSeconds;

	std::shared_ptr<CallbackData> _internalCallbackData;
	std::shared_ptr<CallbackData> _clientCallbackData;
	std::string _referenceToLog;
};