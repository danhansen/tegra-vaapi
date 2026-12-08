# Published Jetson media capacities

[JSON catalog](jetson-media-capacity.json) · [Spreadsheet-ready CSV](jetson-media-capacity.csv)

The catalog contains NVIDIA's maximum concurrent real-time **HEVC** streams
for the named Xavier and Orin modules, plus **AVC and VP9 on Xavier NX**.
It includes the listed encoder operating points and distinct decode profile
groups. This is reference data for device selection and VA query validation.
Board acceptance in this project covers Xavier NX. The other SKU rows are
manufacturer ratings.

## Reading the records

Select the SKU, codec, direction and profile group or encoder performance
preset before reading a count. The columns `1080p30`, `1080p60`, `2160p30`,
`2160p60` and `4320p30` describe alternative homogeneous workloads. Entries
are whole-module stream counts. A blank CSV cell or JSON null means the
particular value was unspecified or withheld with an explanation. Fields
`mpix_per_s` and `mpix_multiplier` retain the separately published
pixel-processing rate. A source entry of “2 × 350 MP/s” is represented by
350, multiplier 2 and scope `per_instance`. The literal single-engine
rate can be used for a session confined to that instance. Orin module
rates have scope `module`. A data-sheet scalar rate does not establish
how many concurrent surfaces the driver can allocate.

For a VA estimate using 16×16 macroblocks, convert a supported pixel
rate with `floor(mpix_per_s × 1,000,000 / 256)`. For example, the Xavier
NX HEVC HP encode row gives **1,367,187 macroblocks/s per encoder**.
Using the module multiplier would advertise both encoders for a session.
A VA query is constrained by its processing parameters. Select only a
matching operating point and qualify the driver configuration separately.
Memory, reference/reorder depth, surface layouts, host upload/readback,
VIC use and shared workload affect achieved application capacity.
[libva processing-rate contract](https://github.com/intel/libva/blob/master/va/va.h) · [Measured media clocks](../references.md#media-clocks-during-matched-decode-and-encode)

HP, UHP and HQ are source encoder performance/quality operating points.
The corresponding HEVC syntax profile is unspecified wherever the encode
table gives only such a preset. Map a concrete API preset to these rows
only with a documented or verified correspondence. The reviewed media
tables give no stream-count breakdown by JetPack `nvpmodel`. Their
`power_mode` field is therefore null. JetPack 6.2 adds Super power
configurations to existing Orin NX and Nano production modules.
The NVIDIA product table explicitly lists 11×1080p30 HEVC decode for
the **Orin Nano Super Developer Kit**. No separate count for a selected
25 W/40 W/MAXN SUPER operating point was established in these sources.
[NVIDIA Orin product comparison](https://www.nvidia.com/en-us/autonomous-machines/embedded-systems/jetson-orin/) · [NVIDIA Super Mode guidance](https://developer.nvidia.com/blog/nvidia-jetpack-6-2-brings-super-mode-to-nvidia-jetson-orin-nano-and-jetson-orin-nx-modules/)

## Checks at 1080p30

| SKU | HEVC decode streams, ordinary profile row | HEVC encode streams by published operating point |
|---|---:|---|
| Xavier NX 8GB / 16GB | 44 | HP 10, UHP 22 |
| AGX Xavier 8GB | 24 | 14, preset unspecified |
| AGX Xavier 16GB / 32GB / 64GB | 52 | 32, preset unspecified |
| AGX Xavier Industrial 32GB | 36 | 24, preset unspecified |
| Orin Nano 4GB / 8GB / Super Developer Kit | 11 | Software only |
| Orin NX 8GB / 16GB | 18 | HQ 2, HP 6, UHP 12 |
| AGX Orin 32GB | 18 | HQ 2, HP 6, UHP 12 |
| AGX Orin 64GB | 22 | HQ 3, HP 8, UHP 16 |
| AGX Orin Industrial 64GB | 23 | HQ 3, HP 7, UHP 15 |
| AGX Orin Developer Kit in current product table | 22 | 16, preset unspecified |

Xavier NX data-sheet conditions include 5–10 Mb/s for 1080p, below
20 Mb/s for 2160p and sufficient memory for the high stream counts.
HEVC Main12 excludes monochrome. The Main 444 12 decode row excludes
4:2:2 and monochrome. Multiview counts must respect the source's per-view
qualification. AGX Xavier DS-09654-002 v1.6 prints **12** for industrial
4:4:4 HEVC encode at 4K30 alongside **2 × 400 MP/s**. Twelve UHD30 streams
would require about 2,986 MP/s. The machine-readable count is null and
its qualification retains the printed figure. Other unaffected cells
remain usable. The earlier AGX Xavier 8GB/16GB comparison gives headline
HEVC figures without the detailed chroma/preset breakdown.
[Xavier NX Tables 7–8](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/8/9/0/890d3371f62c86c5cebab090387c784ef83b98a2.pdf#page=16) · [AGX Xavier Tables 4–5](https://openzeka.com/en/wp-content/uploads/2022/08/Jetson-AGX-Xavier-Series-Datasheet_DS09654002v1.6.pdf#page=16) · [AGX Xavier product comparison](https://www.nvidia.com/en-au/autonomous-machines/embedded-systems/jetson-agx-xavier/)

Orin NX DS-10712-001 v1.0 Tables 7–8 and v1.7 Tables 2-7/2-8 agree
on the included HEVC rows. AGX Orin sources distinguish Industrial,
64 GB and 32 GB even where the high-level product table merges other
columns. `max_cumulative_mbps` is reported only where the source
specifies a cumulative bitrate for that row. Nano modules and the Nano
Super kit have no NVENC hardware. The CPU 1080p30 note in the product
comparison supplies neither an HEVC-specific rate nor a concurrent
software stream count. Those records use `implementation=software_only`
with null counts. [Orin NX data sheet](https://www.mouser.com/pdfDocs/Jetson_Orin_NX_DS-10712-001_v10.pdf#page=15) · [Orin Nano data sheet](https://www.mouser.com/pdfDocs/Jetson_Orin_Nano_Series_DS-11105-001_v11.pdf#page=14) · [AGX Orin Tables 4-1–4-6](https://static.generation-robots.com/media/Jetson-AGX-Orin-Data-Sheet.pdf) · [NVIDIA's Nano encoder qualification](https://docs.nvidia.com/jetson/archives/r35.3.1/ReleaseNotes/Jetson_Linux_Release_Notes_r35.3.1.pdf#page=12)
