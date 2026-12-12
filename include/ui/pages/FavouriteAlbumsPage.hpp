/**
 * Lollypop C++ - Favourite Albums Page
 *
 * Shows the same album grid as the Albums page, restricted to albums marked
 * as favourites. The page reuses AlbumsPage's header, tile design, sort
 * control, lazy artwork loading, and empty/error states.
 */

#pragma once

#include <string>

#include "ui/pages/AlbumsPage.hpp"

namespace lollypop {

class MainWindow;
class ILibraryService;

class FavouriteAlbumsPage : public AlbumsPage {
public:
    FavouriteAlbumsPage(MainWindow* main_window, ILibraryService* library_service);
    ~FavouriteAlbumsPage() override;

    FavouriteAlbumsPage(const FavouriteAlbumsPage&) = delete;
    FavouriteAlbumsPage& operator=(const FavouriteAlbumsPage&) = delete;

    std::string get_page_id() const override { return "favorites"; }
};

} // namespace lollypop
