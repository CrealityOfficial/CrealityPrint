#include "Report.hpp"

#include "Hasher.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r::Diagnostics {
namespace {

using json = nlohmann::ordered_json;

bool sample_less(const Sample &lhs, const Sample &rhs)
{
    if (lhs.scope.object_id != rhs.scope.object_id)
        return lhs.scope.object_id < rhs.scope.object_id;
    if (lhs.scope.invocation_id != rhs.scope.invocation_id)
        return lhs.scope.invocation_id < rhs.scope.invocation_id;
    return lhs.fingerprint < rhs.fingerprint;
}

bool error_less(const Error &lhs, const Error &rhs)
{
    if (lhs.scope.plate_id != rhs.scope.plate_id)
        return lhs.scope.plate_id < rhs.scope.plate_id;
    if (lhs.scope.object_id != rhs.scope.object_id)
        return lhs.scope.object_id < rhs.scope.object_id;
    if (lhs.scope.invocation_id != rhs.scope.invocation_id)
        return lhs.scope.invocation_id < rhs.scope.invocation_id;
    if (lhs.path != rhs.path)
        return lhs.path < rhs.path;
    return lhs.message < rhs.message;
}

std::string aggregate(const std::string &path, std::vector<Sample> samples)
{
    std::sort(samples.begin(), samples.end(), sample_less);
    Hasher hasher;
    hasher.add_string(path);
    hasher.add_unsigned(samples.size());

    for (const Sample &sample : samples) 
    {
        hasher.add_unsigned(sample.scope.object_id);
        hasher.add_unsigned(sample.scope.invocation_id);
        hasher.add_string(sample.fingerprint);
    }
    return hasher.digest();
}

json serialize_indexed_samples(const std::vector<Sample> &samples)
{
    struct IndexedSample
    {
        const Sample *sample;
        size_t        sequence_index;
    };

    std::map<size_t, size_t> sequence_indices;
    std::vector<IndexedSample> indexed_samples;
    indexed_samples.reserve(samples.size());
    for (const Sample &sample : samples) {
        // A path recorded once per object still needs sample details when a
        // plate contains multiple objects. Without these entries an aggregate
        // mismatch cannot be attributed to the object that changed.
        if (sample.scope.invocation_id != 0 || samples.size() > 1)
            indexed_samples.push_back({&sample, sequence_indices[sample.scope.object_id]++});
    }
    std::sort(indexed_samples.begin(), indexed_samples.end(),
              [](const IndexedSample &lhs, const IndexedSample &rhs) {
                  return sample_less(*lhs.sample, *rhs.sample);
              });

    json result = json::array();
    for (const IndexedSample &indexed_sample : indexed_samples) {
        const Sample &sample = *indexed_sample.sample;
        const bool indexed_invocation = sample.scope.invocation_id != 0;
        json item = {
            {"sample_id", indexed_invocation ? sample.scope.invocation_id - 1 : 0},
            {"sequence_index", indexed_invocation ? indexed_sample.sequence_index : 0},
            {"fingerprint", sample.fingerprint}
        };
        if (sample.scope.object_id != no_object)
            item["object_id"] = sample.scope.object_id;
        result.push_back(std::move(item));
    }
    return result;
}

} // namespace

void Report::begin_plate(int plate_id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_plates.try_emplace(plate_id);
}

void Report::record(const Scope &scope, std::string path,
                    std::string fingerprint)
{
    if (scope.plate_id <= 0)
        throw std::invalid_argument("diagnostic plate_id must be positive");

    if (path.empty())
        throw std::invalid_argument("fingerprint path must not be empty");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_plates[scope.plate_id][std::move(path)].push_back(Sample{scope, std::move(fingerprint)});
}

bool Report::has_open_module_boundary(const Scope &scope, const std::string &module) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto plate = m_plates.find(scope.plate_id);
    if (plate == m_plates.end()) return false;
    const auto count = [&](const char *suffix) {
        const auto path = plate->second.find("module." + module + suffix);
        if (path == plate->second.end()) return size_t(0);
        return size_t(std::count_if(path->second.begin(), path->second.end(), [&](const Sample &sample) {
            return sample.scope.object_id == scope.object_id;
        }));
    };
    const size_t inputs = count(".input"), outputs = count(".output");
    if (outputs > inputs || inputs > outputs + 1)
        throw std::logic_error("invalid module input/output boundary state");
    return inputs == outputs + 1;
}

void Report::record_module_boundary(const Scope &scope, const std::string &module,
                                    bool input, std::string fingerprint)
{
    if (scope.plate_id <= 0 || scope.object_id == no_object)
        throw std::invalid_argument("module boundary requires plate and object scope");
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string prefix = "module." + module;
    auto &paths = m_plates[scope.plate_id];
    auto &inputs = paths[prefix + ".input"];
    auto &outputs = paths[prefix + ".output"];
    const auto count = [&](const std::vector<Sample> &samples) {
        return std::count_if(samples.begin(), samples.end(), [&](const Sample &sample) {
            return sample.scope.object_id == scope.object_id;
        });
    };
    const auto input_count = count(inputs);
    const auto output_count = count(outputs);
    if ((input && input_count != output_count) || (!input && input_count != output_count + 1))
        throw std::logic_error("unpaired module input/output boundary");
    Scope indexed = scope;
    indexed.invocation_id = size_t(input ? input_count + 1 : input_count);
    (input ? inputs : outputs).push_back(Sample{indexed, std::move(fingerprint)});
}

void Report::record_error(const Scope &scope, std::string path,
                          std::string message) noexcept
{
    try 
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_errors.push_back(Error{scope, std::move(path), std::move(message)});
    } 
    catch (...) 
    {
        // Diagnostics must never change the slicing result. If even recording
        // the diagnostic error fails, there is no safe recovery path here.
    }
}

bool Report::save(const std::string &path, std::string &error) const
{
    try
    {
        std::map<int, FingerprintSamples> plates;
        std::vector<Error> errors;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            plates = m_plates;
            errors = m_errors;
        }

        for (const auto &plate : plates) {
            for (const char *module : {"wall", "infill"}) {
                const std::string prefix = std::string("module.") + module;
                const auto inputs = plate.second.find(prefix + ".input");
                const auto outputs = plate.second.find(prefix + ".output");
                if (inputs == plate.second.end()) continue;
                for (const auto &input : inputs->second) {
                    const bool paired = outputs != plate.second.end() &&
                        std::any_of(outputs->second.begin(), outputs->second.end(), [&](const Sample &output) {
                            return input.scope.object_id == output.scope.object_id &&
                                   input.scope.invocation_id == output.scope.invocation_id;
                        });
                    if (!paired) errors.push_back(Error{input.scope, prefix + ".output", "module did not complete"});
                }
            }
        }
        json root = {{"schema_version", 1}, {"plates", json::array()}};
        for (const auto &[plate_id, samples_by_path] : plates)
        {
            json fingerprints = json::array();
            for (const auto &[fingerprint_path, samples] : samples_by_path)
            {
                json item = {
                    {"path", fingerprint_path},
                    {"fingerprint", aggregate(fingerprint_path, samples)},
                    {"sample_count", samples.size()}
                };
                json indexed_samples = serialize_indexed_samples(samples);
                if (!indexed_samples.empty())
                    item["samples"] = std::move(indexed_samples);
                fingerprints.push_back(std::move(item));
            }
            root["plates"].push_back({
                {"plate_id", plate_id},
                {"fingerprints", std::move(fingerprints)}
            });
        }

        if (!errors.empty())
        {
            std::sort(errors.begin(), errors.end(), error_less);
            root["errors"] = json::array();
            for (const Error &item : errors) 
            {
                json error_item = {
                    {"plate_id", item.scope.plate_id},
                    {"path", item.path},
                    {"message", item.message}
                };

                if (item.scope.object_id != no_object)
                    error_item["object_id"] = item.scope.object_id;

                if (item.scope.invocation_id != 0)
                    error_item["sample_id"] = item.scope.invocation_id - 1;

                root["errors"].push_back(std::move(error_item));
            }
        }

        boost::nowide::ofstream stream(path, std::ios::binary | std::ios::trunc);
        if (!stream) 
        {
            error = "cannot open fingerprint report for writing: " + path;
            return false;
        }

        stream << root.dump(2) << '\n';
        if (!stream) 
        {
            error = "failed to write fingerprint report: " + path;
            return false;
        }
        return true;
    }
    catch (const std::exception &exception) 
    {
        error = "failed to build fingerprint report: " + std::string(exception.what());
        return false;
    }
}

} // namespace Slic3r::Diagnostics
