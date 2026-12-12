/**
 * Lollypop C++ - Favourite Albums Page Implementation
 *
 * The visual design lives in AlbumsPage; this page only selects the
 * favourites-only data set and its navigation id.
 */

#include "ui/pages/FavouriteAlbumsPage.hpp"

namespace lollypop {

FavouriteAlbumsPage::FavouriteAlbumsPage(
    MainWindow* main_window, ILibraryService* library_service)
    : AlbumsPage(main_window, library_service, true) {}

FavouriteAlbumsPage::~FavouriteAlbumsPage() = default;

} // namespace lollypop
