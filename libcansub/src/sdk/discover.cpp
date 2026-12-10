/* DNS-SD discovery of CANsub devices, on the SDK's scan. See discover.hpp for what it is for.
 *
 * The SDK sends the query on every IPv4 interface with multicast, so a USB-attached CANsub on its
 * own little subnet is found too, and repeats it once in case a packet is lost. This file only
 * turns its results into device_info_t and fixes the order. */

#include "cansub/discover.hpp"

#include <algorithm>
#include <cstring>

#include "cansub/cansub_socket_glue_helpers.h"
#include "convert.hpp"

namespace cansub
{

namespace
{

/* The SDK reports at most this many devices per scan. */
constexpr size_t max_devices = 32;

bool ends_with(const std::string &text, const char *suffix)
{
    const size_t length = strlen(suffix);

    return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

} // namespace

bool device_info_t::supported() const
{
    /* An advertisement without an api record is not evidence of incompatibility, so it is given the
     * benefit of the doubt and left for bus::open to judge. Otherwise the SDK decides. */
    return api.empty() || sdk::api_supported(api);
}

status_t discover(std::vector<device_info_t> &out, int timeout_ms)
{
    out.clear();

    cansub_socket_glue_device found[max_devices];
    const cansub_result count = cansub_socket_glue_scan(
        found, max_devices, (uint32_t)(timeout_ms > 0 ? timeout_ms : 0), nullptr);

    if (count == CANSUB_RESULT_NOT_FOUND)
    {
        return status_t::ok; /* no network at all is not a failure to discover */
    }

    if (count < 0)
    {
        return status_t::connect_failed;
    }

    for (size_t i = 0; i < std::min((size_t)count, max_devices); i++)
    {
        const cansub_socket_glue_device &device = found[i];
        device_info_t info;

        info.hostname = device.host;
        info.address = device.address;
        info.port = device.port;
        info.api = sdk::api_version_text(device.api_version);
        info.channels = (int)device.channels;

        /* The hostname is "<device-id>-usb.local" or "<device-id>-eth.local". */
        info.id = (device.device_id[0] != '\0') ? std::string(device.device_id) : info.hostname;
        info.usb = ends_with(info.hostname, "-usb.local");

        out.push_back(info);
    }

    /* Sorted by id, and USB before Ethernet when one device advertises both, so a given set of
     * devices always maps to the same DeviceIDs. */
    std::sort(out.begin(), out.end(), [](const device_info_t &a, const device_info_t &b) {
        if (a.id != b.id)
        {
            return a.id < b.id;
        }

        return a.usb && !b.usb;
    });

    return status_t::ok;
}

} // namespace cansub
