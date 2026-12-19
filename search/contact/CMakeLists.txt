add_library(contactsearchstore MODULE)
target_sources(
    contactsearchstore
    PRIVATE
        contactsearchstore.cpp
        ../pimsearchstore.cpp
        contactsearchstore.h
        ../pimsearchstore.h
)

if(COMPILE_WITH_UNITY_CMAKE_SUPPORT)
    set_target_properties(
        contactsearchstore
        PROPERTIES
            UNITY_BUILD
                ON
    )
endif()

target_link_libraries(
    contactsearchstore
    Qt::Core
    KPim6::AkonadiCore
    ${XAPIAN_LIBRARIES}
    KPim6AkonadiSearchCore
    KPim6AkonadiSearchXapian
)

install(TARGETS contactsearchstore DESTINATION ${KDE_INSTALL_PLUGINDIR}/pim6/akonadi)
