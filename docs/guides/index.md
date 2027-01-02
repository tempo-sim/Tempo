# Guides

Task-shaped documentation: how to extend Tempo, ship it, test it, and unstick it.

<div class="grid cards" markdown>

-   **[Tempo + CitySample](citysample.md)**

    ---

    The short path from a stock CitySample checkout to a running Tempo server, and the two
    plugins the two projects both ship.

-   **[CARLA sensor benchmark](carla-benchmark.md)**

    ---

    Time the same camera and lidar through CARLA's sensors, TempoCarlaBridge and Tempo's own API,
    on the same recorded drive.

-   **[Adding your own services](custom-services.md)**

    ---

    Define `.proto` services in your own module and get generated Python, Rust and C++ clients for
    free. Walked through end to end with the Greeter plugin.

-   **[The reflected API, step by step](reflected-api.md)**

    ---

    Set up a Python environment where a renamed property is a type error before anything runs:
    install, configure a checker, run the example, watch drift get caught.

-   **[Packaging](packaging.md)**

    ---

    Build a standalone binary, and what changes about naming and content when you do.

-   **[Continuous integration](continuous-integration.md)**

    ---

    The reusable GitHub Actions workflows.

-   **[Testing](testing.md)**

    ---

    C++ automation tests, and the packaged-build Python and Rust client API suites.

-   **[Troubleshooting](troubleshooting.md)**

    ---

    Known failure modes and what to do about them.

-   **[Contributing to these docs](documentation.md)**

    ---

    Build the site locally, and the conventions this documentation follows.

</div>
