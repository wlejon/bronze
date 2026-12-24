// The English long names of the times that zones' clocks show ("Central
// Daylight Time"): what ends Date.prototype.toString, and `timeZoneName:
// "long"`. A table of bronze's own, because an operating system's names are in
// its user's language and differ between machines.

#include "runtime/date.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>

namespace bronze::runtime::datetime {
namespace {

// A time that zones share. A name holds only where the clock is at its offset:
// a zone that kept another time once is named by the offset for that date.
struct NamedTime {
    int standardMinutes;
    const char* standard;
    int summerMinutes;     // meaningful where `summer` is given
    const char* summer;
    const char* zones;     // separated by single spaces, with one at each end
};

constexpr NamedTime kNamedTimes[] = {
    {-660, "Samoa Standard Time", 0, nullptr, " Pacific/Pago_Pago Pacific/Midway Pacific/Samoa US/Samoa "},
    {-600, "Hawaii-Aleutian Standard Time", -540, "Hawaii-Aleutian Daylight Time",
     " Pacific/Honolulu Pacific/Johnston US/Hawaii HST America/Adak America/Atka US/Aleutian "},
    {-540, "Alaska Standard Time", -480, "Alaska Daylight Time",
     " America/Anchorage America/Juneau America/Sitka America/Metlakatla America/Nome America/Yakutat US/Alaska "},
    {-480, "Pacific Standard Time", -420, "Pacific Daylight Time",
     " America/Los_Angeles America/Vancouver America/Tijuana America/Ensenada America/Santa_Isabel US/Pacific "
     "Canada/Pacific Mexico/BajaNorte PST8PDT "},
    {-420, "Mountain Standard Time", -360, "Mountain Daylight Time",
     " America/Denver America/Phoenix America/Boise America/Edmonton America/Cambridge_Bay America/Inuvik "
     "America/Yellowknife America/Ciudad_Juarez America/Creston America/Dawson_Creek America/Fort_Nelson "
     "America/Shiprock Navajo US/Mountain US/Arizona Canada/Mountain MST MST7MDT "},
    {-420, "Mexican Pacific Standard Time", -360, "Mexican Pacific Daylight Time",
     " America/Mazatlan America/Hermosillo Mexico/BajaSur "},
    {-420, "Yukon Time", 0, nullptr, " America/Whitehorse America/Dawson Canada/Yukon "},
    {-360, "Central Standard Time", -300, "Central Daylight Time",
     " America/Chicago America/Winnipeg America/Mexico_City America/Monterrey America/Merida America/Matamoros "
     "America/Ojinaga America/Chihuahua America/Bahia_Banderas America/Indiana/Knox America/Knox_IN "
     "America/Indiana/Tell_City America/Menominee America/North_Dakota/Beulah America/North_Dakota/Center "
     "America/North_Dakota/New_Salem America/Rainy_River America/Rankin_Inlet America/Resolute America/Regina "
     "America/Swift_Current America/Costa_Rica America/El_Salvador America/Guatemala America/Managua "
     "America/Tegucigalpa America/Belize US/Central US/Indiana-Starke Canada/Central Canada/Saskatchewan "
     "Mexico/General CST6CDT "},
    {-300, "Eastern Standard Time", -240, "Eastern Daylight Time",
     " America/New_York America/Toronto America/Detroit America/Montreal America/Nassau America/Iqaluit "
     "America/Nipigon America/Thunder_Bay America/Pangnirtung America/Port-au-Prince America/Grand_Turk "
     "America/Kentucky/Louisville America/Louisville America/Kentucky/Monticello America/Indiana/Indianapolis "
     "America/Indianapolis America/Fort_Wayne America/Indiana/Marengo America/Indiana/Petersburg "
     "America/Indiana/Vevay America/Indiana/Vincennes America/Indiana/Winamac America/Panama America/Jamaica "
     "America/Cayman America/Cancun America/Atikokan America/Coral_Harbour US/Eastern US/Michigan "
     "US/East-Indiana Canada/Eastern Jamaica EST EST5EDT "},
    {-300, "Cuba Standard Time", -240, "Cuba Daylight Time", " America/Havana Cuba "},
    {-300, "Colombia Standard Time", 0, nullptr, " America/Bogota "},
    {-300, "Peru Standard Time", 0, nullptr, " America/Lima "},
    {-300, "Ecuador Time", 0, nullptr, " America/Guayaquil "},
    {-300, "Acre Standard Time", 0, nullptr, " America/Rio_Branco America/Eirunepe America/Porto_Acre Brazil/Acre "},
    {-240, "Atlantic Standard Time", -180, "Atlantic Daylight Time",
     " America/Halifax America/Glace_Bay America/Moncton America/Goose_Bay America/Puerto_Rico America/Santo_Domingo "
     "America/Barbados America/Martinique America/Port_of_Spain America/Curacao America/Aruba America/Antigua "
     "America/Anguilla America/Dominica America/Grenada America/Guadeloupe America/St_Kitts America/St_Lucia "
     "America/St_Thomas America/St_Vincent America/Tortola America/Virgin America/Montserrat America/Kralendijk "
     "America/Lower_Princes America/Marigot America/St_Barthelemy America/Blanc-Sablon America/Thule "
     "Atlantic/Bermuda Canada/Atlantic "},
    {-240, "Venezuela Time", 0, nullptr, " America/Caracas "},
    {-240, "Bolivia Time", 0, nullptr, " America/La_Paz "},
    {-240, "Guyana Time", 0, nullptr, " America/Guyana "},
    {-240, "Amazon Standard Time", -180, "Amazon Summer Time",
     " America/Manaus America/Cuiaba America/Campo_Grande America/Boa_Vista America/Porto_Velho Brazil/West "},
    {-240, "Chile Standard Time", -180, "Chile Summer Time", " America/Santiago Chile/Continental "},
    {-210, "Newfoundland Standard Time", -150, "Newfoundland Daylight Time",
     " America/St_Johns Canada/Newfoundland "},
    {-180, "Brasilia Standard Time", -120, "Brasilia Summer Time",
     " America/Sao_Paulo America/Bahia America/Fortaleza America/Recife America/Belem America/Maceio "
     "America/Araguaina America/Santarem Brazil/East "},
    {-180, "Argentina Standard Time", -120, "Argentina Summer Time",
     " America/Argentina/Buenos_Aires America/Buenos_Aires America/Argentina/Cordoba America/Cordoba America/Rosario "
     "America/Argentina/Catamarca America/Catamarca America/Argentina/Jujuy America/Jujuy America/Argentina/La_Rioja "
     "America/Argentina/Mendoza America/Mendoza America/Argentina/Rio_Gallegos America/Argentina/Salta "
     "America/Argentina/San_Juan America/Argentina/Tucuman America/Argentina/Ushuaia "},
    {-180, "Uruguay Standard Time", -120, "Uruguay Summer Time", " America/Montevideo "},
    {-180, "French Guiana Time", 0, nullptr, " America/Cayenne "},
    {-180, "Suriname Time", 0, nullptr, " America/Paramaribo "},
    {-180, "St. Pierre & Miquelon Standard Time", -120, "St. Pierre & Miquelon Daylight Time", " America/Miquelon "},
    {-120, "Fernando de Noronha Standard Time", 0, nullptr, " America/Noronha Brazil/DeNoronha "},
    {-60, "Cape Verde Standard Time", 0, nullptr, " Atlantic/Cape_Verde "},
    {-60, "Azores Standard Time", 0, "Azores Summer Time", " Atlantic/Azores "},
    {0, "Greenwich Mean Time", 60, "British Summer Time",
     " Europe/London GB GB-Eire Europe/Belfast Europe/Guernsey Europe/Isle_of_Man Europe/Jersey "},
    {0, "Greenwich Mean Time", 60, "Irish Standard Time", " Europe/Dublin Eire "},
    {0, "Greenwich Mean Time", 0, nullptr,
     " Atlantic/Reykjavik Iceland Africa/Abidjan Africa/Accra Africa/Dakar Africa/Bamako Africa/Banjul Africa/Bissau "
     "Africa/Conakry Africa/Freetown Africa/Lome Africa/Monrovia Africa/Nouakchott Africa/Ouagadougou "
     "Africa/Sao_Tome Africa/Timbuktu Atlantic/St_Helena America/Danmarkshavn "},
    {0, "Western European Standard Time", 60, "Western European Summer Time",
     " Europe/Lisbon Portugal Atlantic/Canary Atlantic/Madeira Atlantic/Faroe Atlantic/Faeroe WET "},
    {60, "Central European Standard Time", 120, "Central European Summer Time",
     " Europe/Berlin Europe/Paris Europe/Madrid Europe/Rome Europe/Amsterdam Europe/Brussels Europe/Vienna "
     "Europe/Zurich Europe/Stockholm Europe/Oslo Europe/Copenhagen Europe/Prague Europe/Warsaw Poland "
     "Europe/Budapest Europe/Belgrade Europe/Zagreb Europe/Ljubljana Europe/Sarajevo Europe/Skopje "
     "Europe/Podgorica Europe/Bratislava Europe/Luxembourg Europe/Monaco Europe/Malta Europe/Andorra Europe/Vaduz "
     "Europe/San_Marino Europe/Vatican Europe/Tirane Europe/Gibraltar Europe/Busingen Arctic/Longyearbyen "
     "Atlantic/Jan_Mayen Africa/Ceuta Africa/Tunis Africa/Algiers CET MET "},
    {60, "West Africa Standard Time", 0, nullptr,
     " Africa/Lagos Africa/Bangui Africa/Brazzaville Africa/Douala Africa/Kinshasa Africa/Libreville Africa/Luanda "
     "Africa/Malabo Africa/Ndjamena Africa/Niamey Africa/Porto-Novo "},
    {120, "Eastern European Standard Time", 180, "Eastern European Summer Time",
     " Europe/Athens Europe/Helsinki Europe/Mariehamn Europe/Kiev Europe/Kyiv Europe/Uzhgorod Europe/Zaporozhye "
     "Europe/Bucharest Europe/Sofia Europe/Riga Europe/Tallinn Europe/Vilnius Europe/Chisinau Europe/Tiraspol "
     "Europe/Kaliningrad Europe/Nicosia Asia/Nicosia Asia/Beirut Africa/Cairo Egypt Africa/Tripoli Libya EET "
     "Asia/Gaza Asia/Hebron "},
    {120, "Israel Standard Time", 180, "Israel Daylight Time", " Asia/Jerusalem Asia/Tel_Aviv Israel "},
    {120, "South Africa Standard Time", 0, nullptr, " Africa/Johannesburg Africa/Maseru Africa/Mbabane "},
    {120, "Central Africa Time", 0, nullptr,
     " Africa/Maputo Africa/Harare Africa/Lusaka Africa/Kigali Africa/Lubumbashi Africa/Blantyre Africa/Bujumbura "
     "Africa/Gaborone Africa/Khartoum Africa/Juba Africa/Windhoek "},
    {180, "East Africa Time", 0, nullptr,
     " Africa/Nairobi Africa/Addis_Ababa Africa/Asmara Africa/Asmera Africa/Dar_es_Salaam Africa/Djibouti "
     "Africa/Kampala Africa/Mogadishu Indian/Antananarivo Indian/Comoro Indian/Mayotte "},
    {180, "Moscow Standard Time", 240, "Moscow Summer Time",
     " Europe/Moscow W-SU Europe/Minsk Europe/Simferopol "},
    {180, "Arabian Standard Time", 0, nullptr,
     " Asia/Riyadh Asia/Kuwait Asia/Aden Asia/Bahrain Asia/Qatar Asia/Baghdad "},
    {210, "Iran Standard Time", 270, "Iran Daylight Time", " Asia/Tehran Iran "},
    {240, "Gulf Standard Time", 0, nullptr, " Asia/Dubai Asia/Muscat "},
    {240, "Armenia Standard Time", 300, "Armenia Summer Time", " Asia/Yerevan "},
    {240, "Azerbaijan Standard Time", 300, "Azerbaijan Summer Time", " Asia/Baku "},
    {240, "Georgia Standard Time", 300, "Georgia Summer Time", " Asia/Tbilisi "},
    {240, "Samara Standard Time", 300, "Samara Summer Time", " Europe/Samara "},
    {240, "Mauritius Standard Time", 0, nullptr, " Indian/Mauritius "},
    {240, "Seychelles Time", 0, nullptr, " Indian/Mahe "},
    {240, "R\xc3\xa9union Time", 0, nullptr, " Indian/Reunion "},
    {270, "Afghanistan Time", 0, nullptr, " Asia/Kabul "},
    {300, "Pakistan Standard Time", 360, "Pakistan Summer Time", " Asia/Karachi "},
    {300, "Uzbekistan Standard Time", 0, nullptr, " Asia/Tashkent Asia/Samarkand "},
    {300, "Turkmenistan Standard Time", 0, nullptr, " Asia/Ashgabat Asia/Ashkhabad "},
    {300, "Tajikistan Time", 0, nullptr, " Asia/Dushanbe "},
    {300, "Yekaterinburg Standard Time", 360, "Yekaterinburg Summer Time", " Asia/Yekaterinburg "},
    {300, "Maldives Time", 0, nullptr, " Indian/Maldives "},
    {330, "India Standard Time", 0, nullptr, " Asia/Kolkata Asia/Calcutta Asia/Colombo "},
    {345, "Nepal Time", 0, nullptr, " Asia/Kathmandu Asia/Katmandu "},
    {360, "Bangladesh Standard Time", 420, "Bangladesh Summer Time", " Asia/Dhaka Asia/Dacca "},
    {360, "Bhutan Time", 0, nullptr, " Asia/Thimphu Asia/Thimbu "},
    {360, "Kyrgyzstan Time", 0, nullptr, " Asia/Bishkek "},
    {360, "Omsk Standard Time", 420, "Omsk Summer Time", " Asia/Omsk "},
    {390, "Myanmar Time", 0, nullptr, " Asia/Yangon Asia/Rangoon "},
    {420, "Indochina Time", 0, nullptr,
     " Asia/Bangkok Asia/Ho_Chi_Minh Asia/Saigon Asia/Phnom_Penh Asia/Vientiane "},
    {420, "Western Indonesia Time", 0, nullptr, " Asia/Jakarta Asia/Pontianak "},
    {420, "Novosibirsk Standard Time", 480, "Novosibirsk Summer Time", " Asia/Novosibirsk "},
    {420, "Krasnoyarsk Standard Time", 480, "Krasnoyarsk Summer Time", " Asia/Krasnoyarsk Asia/Novokuznetsk "},
    {480, "China Standard Time", 540, "China Daylight Time",
     " Asia/Shanghai Asia/Chongqing Asia/Chungking Asia/Harbin Asia/Macau Asia/Macao PRC "},
    {480, "Hong Kong Standard Time", 540, "Hong Kong Summer Time", " Asia/Hong_Kong Hongkong "},
    {480, "Taipei Standard Time", 540, "Taipei Daylight Time", " Asia/Taipei ROC "},
    {480, "Singapore Standard Time", 0, nullptr, " Asia/Singapore Singapore "},
    {480, "Malaysia Time", 0, nullptr, " Asia/Kuala_Lumpur Asia/Kuching "},
    {480, "Philippine Standard Time", 0, nullptr, " Asia/Manila "},
    {480, "Central Indonesia Time", 0, nullptr, " Asia/Makassar Asia/Ujung_Pandang "},
    {480, "Brunei Darussalam Time", 0, nullptr, " Asia/Brunei "},
    {480, "Irkutsk Standard Time", 540, "Irkutsk Summer Time", " Asia/Irkutsk "},
    {480, "Ulaanbaatar Standard Time", 540, "Ulaanbaatar Summer Time", " Asia/Ulaanbaatar Asia/Ulan_Bator "},
    {480, "Australian Western Standard Time", 540, "Australian Western Daylight Time",
     " Australia/Perth Australia/West "},
    {540, "Japan Standard Time", 600, "Japan Daylight Time", " Asia/Tokyo Japan "},
    {540, "Korean Standard Time", 600, "Korean Daylight Time", " Asia/Seoul Asia/Pyongyang ROK "},
    {540, "Eastern Indonesia Time", 0, nullptr, " Asia/Jayapura "},
    {540, "Yakutsk Standard Time", 600, "Yakutsk Summer Time", " Asia/Yakutsk Asia/Chita Asia/Khandyga "},
    {570, "Australian Central Standard Time", 630, "Australian Central Daylight Time",
     " Australia/Adelaide Australia/Darwin Australia/Broken_Hill Australia/North Australia/South "
     "Australia/Yancowinna "},
    {600, "Australian Eastern Standard Time", 660, "Australian Eastern Daylight Time",
     " Australia/Sydney Australia/Melbourne Australia/Brisbane Australia/Hobart Australia/Currie Australia/Lindeman "
     "Australia/ACT Australia/Canberra Australia/NSW Australia/Queensland Australia/Tasmania Australia/Victoria "
     "Antarctica/Macquarie "},
    {600, "Vladivostok Standard Time", 660, "Vladivostok Summer Time", " Asia/Vladivostok Asia/Ust-Nera "},
    {600, "Chamorro Standard Time", 0, nullptr, " Pacific/Guam Pacific/Saipan "},
    {600, "Papua New Guinea Time", 0, nullptr, " Pacific/Port_Moresby "},
    {630, "Lord Howe Standard Time", 660, "Lord Howe Daylight Time", " Australia/Lord_Howe Australia/LHI "},
    {660, "New Caledonia Standard Time", 720, "New Caledonia Summer Time", " Pacific/Noumea "},
    {660, "Solomon Islands Time", 0, nullptr, " Pacific/Guadalcanal "},
    {660, "Magadan Standard Time", 720, "Magadan Summer Time", " Asia/Magadan "},
    {720, "New Zealand Standard Time", 780, "New Zealand Daylight Time",
     " Pacific/Auckland NZ Antarctica/McMurdo Antarctica/South_Pole "},
    {720, "Fiji Standard Time", 780, "Fiji Summer Time", " Pacific/Fiji "},
    {765, "Chatham Standard Time", 825, "Chatham Daylight Time", " Pacific/Chatham NZ-CHAT "},
    {780, "Tonga Standard Time", 840, "Tonga Summer Time", " Pacific/Tongatapu "},
    {780, "Apia Standard Time", 840, "Apia Daylight Time", " Pacific/Apia "},
    {840, "Line Islands Time", 0, nullptr, " Pacific/Kiritimati "},
};

}  // namespace

std::string timeZoneLongName(double tUtc, std::string_view canonicalZone) {
    const std::string zone = canonicalZone.empty() ? defaultTimeZone() : std::string(canonicalZone);
    if (zone == "UTC") return "Coordinated Universal Time";
    if (!std::isfinite(tUtc)) tUtc = 0.0;
    const double offsetMs = canonicalZone.empty() ? localOffsetMs(tUtc) : timeZoneOffsetMs(tUtc, canonicalZone);
    const double minutes = offsetMs / 60000.0;
    const std::string wanted = " " + zone + " ";
    for (const NamedTime& time : kNamedTimes) {
        if (std::string_view(time.zones).find(wanted) == std::string_view::npos) continue;
        if (minutes == time.standardMinutes) return time.standard;
        if (time.summer && minutes == time.summerMinutes) return time.summer;
        break;
    }
    if (offsetMs == 0.0) return "Greenwich Mean Time";
    const int whole = static_cast<int>(std::abs(minutes));
    char buf[24];
    std::snprintf(buf, sizeof(buf), "GMT%c%02d:%02d", offsetMs < 0 ? '-' : '+', whole / 60, whole % 60);
    return buf;
}

}  // namespace bronze::runtime::datetime
